#include "WipeTowerMultiDiameterSupport.hpp"

#include "../BoundingBox.hpp"
#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../GCodeWriter.hpp"
#include "../PrintConfig.hpp"
#include "../libslic3r.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include <boost/log/trivial.hpp>

namespace Slic3r::MultiDiameter {
namespace {

bool positive(double value) { return std::isfinite(value) && value > 0.; }
bool close(double a, double b) { return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= EPSILON; }
bool same_volume(double a, double b)
{
    return std::isfinite(a) && std::isfinite(b) &&
        std::abs(a - b) <= EPSILON + 1e-7 * std::max(std::abs(a), std::abs(b));
}

// Only boolean/coordinate rounding is tolerated. In particular, this is not
// a printable-feature-area threshold or permission to delete thin geometry.
float geometry_tolerance() { return 2.f; }
bool meaningful(const ExPolygons &area)
{
    return !area.empty() && !offset_ex(area, -geometry_tolerance()).empty();
}
bool same_area(const ExPolygons &a, const ExPolygons &b)
{
    if (a == b) return true;
    return !meaningful(diff_ex(a, b)) && !meaningful(diff_ex(b, a));
}
bool outside(const ExPolygons &a, const ExPolygons &b)
{
    return meaningful(diff_ex(a, b));
}
bool lines_outside(const Polylines &lines, const ExPolygons &area)
{
    if (area.empty()) return !lines.empty();
    const Polylines residual = diff_pl(lines, offset_ex(area, geometry_tolerance()));
    return std::any_of(residual.begin(), residual.end(), [](const Polyline &line) {
        return line.length() > geometry_tolerance();
    });
}
// A budgeted purge may introduce one split point on the original closed loop.
bool matches_shaped_wall(const Polylines &lines, const Polyline &outline)
{
    if (lines.size() == 1) return lines.front().points == outline.points;
    if (lines.size() != 2) return false;
    Points joined = lines.front().points;
    const size_t cut = joined.size() - 1;
    const Points &tail = lines.back().points;
    joined.insert(joined.end(), tail.begin() + 1, tail.end());
    if (joined == outline.points) return true;
    if (joined.size() != outline.size() + 1 ||
        Line(joined[cut - 1], joined[cut + 1]).distance_to(joined[cut]) > geometry_tolerance())
        return false;
    joined.erase(joined.begin() + cut);
    return joined == outline.points;
}

bool overlapping_z(const ZSpan &a, const ZSpan &b)
{
    return std::min(a.top_z, b.top_z) > std::max(a.bottom_z, b.bottom_z) + EPSILON;
}

BoundingBox obstacle_test_bounds(const ExPolygons &area)
{
    BoundingBox bounds;
    for (const ExPolygon &polygon : area) {
        bounds.merge(polygon.contour.points);
        for (const Polygon &hole : polygon.holes)
            bounds.merge(hole.points);
    }
    return bounds;
}

PlanError tower_placement_error(TowerOrderFailure reason, const char *message, const TowerBand &band,
                                const ExPolygons &area, double bottom_z, double top_z)
{
    const BoundingBox bounds = get_extents(area);
    std::ostringstream details;
    details.imbue(std::locale::classic());
    details << std::setprecision(12) << message
            << " Plate XY bounds [(" << unscale<double>(bounds.min.x()) << ", " << unscale<double>(bounds.min.y())
            << "), (" << unscale<double>(bounds.max.x()) << ", " << unscale<double>(bounds.max.y())
            << ")] mm, Z [" << bottom_z << ", " << top_z << "] mm.";
    return TowerPlanning::order_error(reason, PlanErrorCode::InvalidReference, details.str(),
        band.id, band.filament_id, band.span.top_z);
}

double interior_depth(const TowerSlot &slot)
{
    return slot.maximum.y() - slot.minimum.y() - 2. * slot.wall_width;
}

double segment_end(const TowerSlot &slot, const TowerBand &band)
{
    return band.interior_y_end_mm == -1. ? interior_depth(slot) : band.interior_y_end_mm;
}

ExPolygons slot_rectangle(const TowerPlanningInput &input, const TowerSlot &slot, double inset,
                          const TowerBand *segment = nullptr, bool deposited = false)
{
    const double x0 = slot.minimum.x() + inset, x1 = slot.maximum.x() - inset;
    const double y0 = slot.minimum.y() + inset + (segment ? segment->interior_y_begin_mm : 0.);
    const double end = !segment ? interior_depth(slot) : deposited && segment->filled_y_end_mm >= 0. ?
        segment->filled_y_end_mm : segment_end(slot, *segment);
    const double y1 = slot.minimum.y() + 2. * slot.wall_width + end - inset;
    if (x1 <= x0 || y1 <= y0) return {};
    const double radians = input.layout.rotation_degrees * PI / 180.;
    const double sine = std::sin(radians), cosine = std::cos(radians);
    Polygon rectangle;
    for (const Vec2d &point : {Vec2d(x0, y0), Vec2d(x1, y0), Vec2d(x1, y1), Vec2d(x0, y1)})
        rectangle.points.push_back(Point::new_scale(Vec2d(
            cosine * point.x() - sine * point.y() + input.layout.origin.x(),
            sine * point.x() + cosine * point.y() + input.layout.origin.y())));
    return {ExPolygon(std::move(rectangle))};
}

ValidationResult check_material(const TowerMaterial &material)
{
    const auto &nozzle = material.nozzle;
    if (nozzle.filament_id == invalid_tool || nozzle.physical_nozzle_id == invalid_tool ||
        !positive(nozzle.diameter) || !positive(nozzle.heights.minimum) ||
        !positive(nozzle.heights.maximum) || nozzle.heights.minimum > nozzle.heights.maximum ||
        material.adhesion_category < 0 ||
        !positive(material.line_width) || !positive(material.preferred_height) ||
        material.preferred_height < nozzle.heights.minimum - EPSILON ||
        material.preferred_height > nozzle.heights.maximum + EPSILON || !positive(material.extrusion_multiplier) ||
        material.line_width <= nozzle.heights.maximum * (1. - PI / 4.) ||
        nozzle.diameter > std::numeric_limits<float>::max() || nozzle.heights.maximum > std::numeric_limits<float>::max())
        return TowerPlanning::error(PlanErrorCode::InvalidNozzle,
            "Tower material requires a resolved nozzle, adhesion category, normal height window and positive flow parameters.",
            0, nozzle.filament_id);
    try {
        const Flow flow(float(material.line_width), float(material.preferred_height), float(nozzle.diameter));
        if (!positive(flow.mm3_per_mm()) || !positive(flow.spacing()))
            return TowerPlanning::error(PlanErrorCode::InvalidNozzle, "Tower material cannot form its declared Flow.", 0, nozzle.filament_id);
    } catch (const FlowError &) {
        return TowerPlanning::error(PlanErrorCode::InvalidNozzle, "Tower material cannot form its declared Flow.", 0, nozzle.filament_id);
    }
    return std::nullopt;
}

} // namespace

TowerMaterialResult tower_material_from_config(const PrintConfig &config, unsigned filament, double print_flow_ratio)
{
    const NozzleResolution resolved = resolve_nozzle_assignment(config, filament);
    if (const auto *failure = std::get_if<PlanError>(&resolved)) return *failure;
    // Material rows are exact: a missing row must not inherit another material's
    // adhesion category or effective extrusion multiplier through get_at().
    if (filament >= config.filament_adhesiveness_category.size() || filament >= config.filament_flow_ratio.size())
        return TowerPlanning::error(PlanErrorCode::InvalidMapping,
            "Tower material is missing its exact adhesion-category or filament-flow row.", 0, filament);
    TowerMaterial material;
    material.nozzle = std::get<NozzleAssignment>(resolved);
    material.adhesion_category = config.filament_adhesiveness_category.values[filament];
    material.line_width = 1.125 * material.nozzle.diameter;
    material.preferred_height = std::clamp(0.5 * material.nozzle.diameter,
        material.nozzle.heights.minimum, material.nozzle.heights.maximum);
    if (!positive(print_flow_ratio) || !positive(config.filament_flow_ratio.values[filament]))
        return TowerPlanning::error(PlanErrorCode::InvalidMapping,
            "Tower print and filament flow ratios must be finite and positive.", 0, filament);
    material.extrusion_multiplier = print_flow_ratio * config.filament_flow_ratio.values[filament];
    if (auto failure = check_material(material)) return *failure;
    return material;
}

namespace {

Vec2d emitted_xy(const Point &p)
{
    return Vec2d(GCodeFormatter::quantize_xyzf(unscale<double>(p.x())),
                 GCodeFormatter::quantize_xyzf(unscale<double>(p.y())));
}

// Only floating point arithmetic on quantized millimetre coordinates needs a
// tolerance here. Slot and bed boolean operations keep their original rules.
constexpr double bearing_epsilon_mm = 1e-7;
using BearingInterval = std::pair<double, double>;

bool clip_bearing_interval(double origin, double rate, double minimum, double maximum, BearingInterval &range)
{
    if (std::abs(rate) < 1e-12)
        return origin >= minimum - bearing_epsilon_mm && origin <= maximum + bearing_epsilon_mm;
    const double a = (minimum - origin) / rate, b = (maximum - origin) / rate;
    range.first = std::max(range.first, std::min(a, b));
    range.second = std::min(range.second, std::max(a, b));
    return range.first <= range.second;
}

void bearing_contact(const TowerPlanning::BridgeBearing &bearing, const Vec2d &start, const Vec2d &direction,
                     double length, std::vector<BearingInterval> &contacts)
{
    const Vec2d delta = start - bearing.start;
    const double x = delta.dot(bearing.axis), dx = direction.dot(bearing.axis);
    const double y = delta.dot(bearing.normal), dy = direction.dot(bearing.normal);
    // A transverse turn sharing an emitted endpoint can tilt slightly after XY rounding.
    // Keep it on the flat end only within half an output step, still clipped to bead width.
    const auto shared_end = [&](double t) {
        const double along = x + t * dx;
        return std::abs(y + t * dy) <= bearing_epsilon_mm &&
            (std::abs(along) <= bearing_epsilon_mm || std::abs(along - bearing.length) <= bearing_epsilon_mm);
    };
    const bool on_end = std::abs(dx) * length < 0.5 * GCodeFormatter::XYZ_EPSILON &&
        (shared_end(0.) || shared_end(length));
    BearingInterval body{0., length};
    if ((on_end || clip_bearing_interval(x, dx, 0., bearing.length, body)) &&
        clip_bearing_interval(y, dy, -bearing.radius, bearing.radius, body))
        contacts.push_back(body);
    // Only uninterrupted extrusion has a round join.
    if (bearing.round_start) {
        const double across = delta.x() * direction.y() - delta.y() * direction.x();
        const double square = bearing.radius * bearing.radius - across * across;
        if (square >= 0.) {
            const double center = -delta.dot(direction), reach = std::sqrt(square);
            BearingInterval cap{std::max(0., center - reach), std::min(length, center + reach)};
            if (cap.first <= cap.second) contacts.push_back(cap);
        }
    }
}

} // namespace

TowerPlanning::BridgeBearings TowerPlanning::rounded_bridge_bearings(const TowerBand &band,
    const std::function<void()> &cancel, const TowerLayout *split_layout)
{
    BridgeBearings bearings;
    const Point *purge_end = nullptr;
    for (const TowerPath &part : band.paths) {
        if (cancel) cancel();
        const Points &points = part.path.polyline.points;
        if (points.empty()) continue;
        const auto deposit = [&](const Vec2d &start, const Vec2d &end, bool joined) {
            const Vec2d delta = end - start;
            const double length = delta.norm();
            if (length == 0.) return;
            const Vec2d axis = delta / length;
            const double radius = 0.5 * part.path.width;
            const Vec2d padding = Vec2d::Constant(radius + bearing_epsilon_mm);
            bearings.push_back({start, axis, Vec2d(-axis.y(), axis.x()), start.cwiseMin(end) - padding,
                start.cwiseMax(end) + padding, length, radius, joined});
        };
        Vec2d start = emitted_xy(points.front());
        size_t first = 1;
        // A rotated first row can quantize differently on either side of
        // the offset. Dry travel and ironing do not create round joins.
        if (split_layout && part.kind == TowerPathKind::Purge) {
            if (const auto split = purge_start_points(part.path.polyline,
                    split_layout->purge_start_offset, split_layout->purge_start_ironing)) {
                const Vec2d entry = emitted_xy(split->entry), tip = emitted_xy(split->tip);
                deposit(entry, start, false);
                deposit(entry, tip, false);
                start = tip;
                if (split->tip == points[1]) ++first;
            }
        }
        // Splitting one row for purge accounting does not interrupt deposition.
        // After XY rounding the two halves can meet at a slight angle.
        bool joined = purge_end && *purge_end == points.front() &&
            (part.kind == TowerPathKind::FinishFill || part.kind == TowerPathKind::MaterialContact);
        for (size_t i = first; i < points.size(); ++i) {
            if ((i % 256) == 0 && cancel) cancel();
            const Vec2d end = emitted_xy(points[i]);
            if (end == start) continue;
            deposit(start, end, joined);
            start = end;
            joined = true;
        }
        purge_end = part.kind == TowerPathKind::Purge && joined ? &points.back() : nullptr;
    }
    return bearings;
}

const char *TowerPlanning::check_emitted_bridge_support(const TowerPlanningInput &input, const TowerBand &upper,
    const std::vector<const BridgeBearings *> &lower, bool continuous_contact, double &longest_mm,
    const std::function<void()> &cancel, bool split_purge)
{
    longest_mm = 0.;
    if (lower.empty()) return "missing_lower_support";
    const TowerMaterial *spec = material(input, upper.filament_id);
    if (!spec) return "missing_material";
    const double limit = tower_bridge_limit(input, *spec, upper.span.height);
    std::vector<BearingInterval> contacts;
    Points scratch;
    for (const TowerPath &part : upper.paths) {
        if (cancel) cancel();
        const Points &points = support_points(part, input.layout, split_purge, scratch);
        for (size_t i = 1; i < points.size(); ++i) {
            if ((i % 32) == 0 && cancel) cancel();
            const Vec2d start = emitted_xy(points[i-1]), end = emitted_xy(points[i]);
            const Vec2d delta = end - start;
            const double length = delta.norm();
            if (length == 0.) continue;
            const Vec2d direction = delta / length, minimum = start.cwiseMin(end), maximum = start.cwiseMax(end);
            contacts.clear();
            bool fully_supported = false;
            for (const BridgeBearings *source : lower) {
                size_t index = 0;
                for (const BridgeBearing &bearing : *source) {
                    if ((++index % 512) == 0 && cancel) cancel();
                    if ((maximum.array() < bearing.minimum.array()).any() || (minimum.array() > bearing.maximum.array()).any())
                        continue;
                    bearing_contact(bearing, start, direction, length, contacts);
                    if (!contacts.empty() && contacts.back().first <= bearing_epsilon_mm &&
                        contacts.back().second >= length - bearing_epsilon_mm) { fully_supported = true; break; }
                }
                if (fully_supported) break;
            }
            if (fully_supported) continue;
            std::sort(contacts.begin(), contacts.end());
            double start_contact = 0., end_contact = 0.;
            for (const auto &[first, last] : contacts) {
                if (first > end_contact + bearing_epsilon_mm) {
                    if (continuous_contact || upper.kind != TowerBandKind::Interior) return "continuous_contact_required";
                    if (!positive(limit)) return "upper_span_unqualified";
                    const double gap = first - end_contact;
                    if (gap > limit + bearing_epsilon_mm) return "bridge_span_exceeded";
                    if (end_contact - start_contact < 0.5 * part.path.width - bearing_epsilon_mm)
                        return "missing_bridge_landing";
                    longest_mm = std::max(longest_mm, gap);
                    start_contact = first;
                }
                end_contact = std::max(end_contact, last);
            }
            if (end_contact < length - bearing_epsilon_mm ||
                (start_contact > 0. && end_contact - start_contact < 0.5 * part.path.width - bearing_epsilon_mm))
                return "missing_bridge_landing";
        }
    }
    return nullptr;
}

const char *TowerPlanning::check_sparse_footprint(const TowerPlanningInput &input, const TowerSlot &slot,
    const TowerBand &band, double limit, double common_edge_height, const ShellWallLayers *walls)
{
    const double spacing = fill_edge_spacing(slot, common_edge_height);
    const ExPolygons centers = slot_rectangle(input, slot, slot.wall_width + 0.5 * spacing, &band, true);
    if (centers.empty()) return "empty_structural_domain";
    const double radius = 0.5 * std::min(limit, std::max(input.layout.width, input.layout.maximum_depth));
    if (!band.support_driven && (!input.use_purge_as_support || limit > 0.) &&
        outside(centers, offset_ex(band.area, float(scale_(radius) + geometry_tolerance()))))
        return "void_exceeds_qualified_spacing";
    // The centre rectangle and the placed path independently round to integer XY.
    // Use the same tolerance as dense-path containment, including the flat rib ends.
    if (!band.support_driven) {
        const ExPolygons deposited = offset_ex(band.area, geometry_tolerance());
        for (const Point &corner : centers.front().contour.points)
            if (!std::any_of(deposited.begin(), deposited.end(), [&](const ExPolygon &piece) { return piece.contains(corner); }))
                return "missing_side_wall_attachment";
    }
    if (common_edge_height > 0.) {
        // Probe inside each long wall. Two XY export units cover the possible
        // relative rounding of rotated wall and rib endpoints. A routed purge
        // is deposited once and can provide a wall landing just like the filler.
        const double inset = slot.wall_width - 2. * GCodeFormatter::XYZ_EPSILON;
        const ExPolygons contact = slot_rectangle(input, slot, inset, &band, true);
        const Points &p = contact.front().contour.points;
        const Polygons ribs = input.use_purge_as_support ? to_polygons(band.area) :
            band.paths.back().path.polygons_covered_by_width(0.f);
        for (size_t i : {size_t(1), size_t(3)}) {
            const Polylines joined = intersection_pl(Polyline(p[i], p[(i + 1) % 4]), ribs);
            const auto bonded = [&](const Polylines &tracks) {
                return std::any_of(tracks.begin(), tracks.end(), [&](const Polyline &track) {
                    return track.length() >= scale_(0.5 * slot.interior_width);
                });
            };
            if (!bonded(joined)) return "missing_common_wall_attachment";
            if (walls) {
                for (auto wall = walls->upper_bound(band.span.bottom_z + EPSILON);
                     wall != walls->end() && wall->second->span.bottom_z < band.span.top_z - EPSILON; ++wall)
                    if (!bonded(intersection_pl(joined, wall->second->area))) return "missing_shaped_wall_attachment";
            }
        }
    }
    return nullptr;
}

bool TowerPlanning::meaningful_bed_overlap(const ExPolygons &area)
{
    return meaningful(area);
}

ValidationResult TowerPlanning::check_bed_boundary(const TowerBand &band, const ExPolygons &bed)
{
    const ExPolygons outside = diff_ex(band.area, bed);
    if (meaningful_bed_overlap(outside))
        return tower_placement_error(TowerOrderFailure::BedBoundary,
            "Actual tower extrusion leaves the usable bed or enters an exclusion.", band,
            outside, band.span.bottom_z, band.span.top_z);
    return std::nullopt;
}

ValidationResult check_tower_obstacles(const MultiDiameterTowerPlan &plan,
    const std::vector<TowerObstacle> &obstacles, TowerPathOverlap *location, const std::function<void()> &cancel)
{
    if (obstacles.empty()) return std::nullopt;
    const auto check_cancel = [&] { if (cancel) cancel(); };
    std::vector<BoundingBox> obstacle_bounds;
    obstacle_bounds.reserve(obstacles.size());
    for (const auto &obstacle : obstacles) {
        check_cancel();
        if (auto failure = validate_z_span(obstacle.span)) return failure;
        if (obstacle.area.empty()) return TowerPlanning::error(PlanErrorCode::InvalidReference, "A tower obstacle has no actual area.");
        obstacle_bounds.push_back(obstacle_test_bounds(obstacle.area));
    }
    size_t obstacle_intersections = 0;

    for (const auto &band : plan.bands) {
        const BoundingBox band_bounds = obstacle_test_bounds(band.area);
        for (size_t i = 0; i < obstacles.size(); ++i) {
            check_cancel();
            const auto &obstacle = obstacles[i];
            if (!overlapping_z(band.span, obstacle.span)) continue;
            const BoundingBox &bounds = obstacle_bounds[i];
            if (band_bounds.defined && bounds.defined && !band_bounds.overlap(bounds)) continue;
            ++obstacle_intersections;
            const ExPolygons overlap = intersection_ex(band.area, obstacle.area);
            if (meaningful(overlap)) {
                const double bottom = std::max(band.span.bottom_z, obstacle.span.bottom_z);
                const double top = std::min(band.span.top_z, obstacle.span.top_z);
                if (location)
                    *location = {overlap.front().contour.points.front(), bottom, top};
                return tower_placement_error(TowerOrderFailure::Obstacle,
                    "Actual tower extrusion intersects a placed model/support/adhesion obstacle.", band, overlap,
                    bottom, top);
            }
        }
    }
    BOOST_LOG_TRIVIAL(info) << "[K3 tower obstacle validation] bands=" << plan.bands.size()
            << " obstacles=" << obstacle_bounds.size() << " exact_intersections=" << obstacle_intersections;
    return std::nullopt;
}

static ValidationResult validate_tower_plan(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &plan, const std::function<void()> &cancel)
{
    const auto check_cancel = [&] { if (cancel) cancel(); };
    check_cancel();
    if (auto failure = validate_plan_stamp(plan.stamp, input.stamp)) return failure;
    const auto fail = [](PlanErrorCode code, const char *message, PlanId id = 0,
                         unsigned filament = invalid_tool, double z = -1.) -> ValidationResult {
        return TowerPlanning::error(code, message, id, filament, z);
    };
    const auto &layout = input.layout;
    if (!std::isfinite(layout.origin.x()) || !std::isfinite(layout.origin.y()) ||
        !std::isfinite(layout.rotation_degrees) || !positive(layout.width) || !positive(layout.minimum_slot_depth) ||
        !positive(layout.maximum_depth) || layout.maximum_depth < layout.minimum_slot_depth ||
        !layout.purge.valid() || !std::isfinite(layout.brim_width) || layout.brim_width < -1. || layout.brim_width > 100. ||
        (layout.corner_rib_length && (!std::isfinite(*layout.corner_rib_length) || *layout.corner_rib_length < 0.)) ||
        !std::isfinite(layout.slot_gap) || layout.slot_gap < 0. || layout.max_slots_per_group == 0 || layout.max_slots_per_group > 16 ||
        layout.max_layout_attempts == 0 || layout.max_bands == 0 || layout.max_path_points == 0 ||
        layout.max_bands > std::numeric_limits<size_t>::max() / 4 || layout.max_path_points > std::numeric_limits<size_t>::max() / 4 ||
        plan.layout_attempts > layout.max_layout_attempts ||
        plan.bands.size() > layout.max_bands)
        return fail(PlanErrorCode::InvalidBand, "Tower layout limits or completed attempt count are invalid.");
    const double coordinate_limit = double(std::numeric_limits<coord_t>::max() / 2) * SCALING_FACTOR;
    const double extent = std::max(std::abs(layout.origin.x()), std::abs(layout.origin.y())) + layout.width + layout.maximum_depth +
        (layout.brim_width < 0. ? 8. : layout.brim_width) + (layout.corner_rib_length ? std::max(2., *layout.corner_rib_length) : 0.);
    if (!positive(SCALING_FACTOR) || !std::isfinite(extent) || extent >= coordinate_limit ||
        std::abs(layout.rotation_degrees) > std::numeric_limits<double>::max() / PI)
        return fail(PlanErrorCode::InvalidBand, "Tower placement exceeds the scaled-coordinate range.");

    std::unordered_map<unsigned, const TowerMaterial *> materials;
    std::unordered_map<unsigned, const TowerMaterial *> physical_materials;
    for (const auto &material : input.materials) {
        check_cancel();
        if (auto failure = check_material(material)) return failure;
        if (!materials.emplace(material.nozzle.filament_id, &material).second)
            return fail(PlanErrorCode::DuplicateId, "Tower material rows repeat a filament.", 0, material.nozzle.filament_id);
        const auto physical = physical_materials.emplace(material.nozzle.physical_nozzle_id, &material);
        if (!physical.second && (physical.first->second->nozzle.diameter != material.nozzle.diameter ||
            physical.first->second->nozzle.heights.minimum != material.nozzle.heights.minimum ||
            physical.first->second->nozzle.heights.maximum != material.nozzle.heights.maximum))
            return fail(PlanErrorCode::InvalidMapping, "One physical nozzle has conflicting diameter/height identities.", 0, material.nozzle.filament_id);
    }
    if (auto failure = TowerPlanning::validate_shell_options(input)) return failure;
    if (input.wall_filament != invalid_tool && !materials.count(input.wall_filament))
        return fail(PlanErrorCode::InvalidMapping, "Fixed tower wall material has no resolved identity.", 0, input.wall_filament);
    std::unordered_map<PlanId, const TowerAnchor *> anchors;
    std::map<std::pair<double, unsigned>, PlanId> source_at_z;
    double prior_z = 0.;
    int prior_phase = 0;
    for (const auto &anchor : input.anchors) {
        check_cancel();
        if (!anchor.event_id || !positive(anchor.execution_z()) || !std::isfinite(anchor.print_z) || anchor.print_z < prior_z || !materials.count(anchor.filament_id))
            return fail(PlanErrorCode::InvalidEvent, "Tower input anchors are not a finite, ordered, resolved source schedule.", anchor.event_id);
        if (!anchors.emplace(anchor.event_id, &anchor).second)
            return fail(PlanErrorCode::DuplicateId, "Tower input repeats an anchor ID.", anchor.event_id);
        if (input.compact_structure && anchor.kind == TowerAnchorKind::Source)
            source_at_z.emplace(std::make_pair(anchor.print_z, anchor.filament_id), anchor.event_id);
        const int phase = anchor.kind == TowerAnchorKind::Priming ? 0 : anchor.kind == TowerAnchorKind::Source ? 1 :
            anchor.kind == TowerAnchorKind::Finish ? 2 : -1;
        if (phase < prior_phase)
            return fail(PlanErrorCode::InvalidEvent, "Tower priming/source/finish anchors are out of lifecycle order.", anchor.event_id);
        prior_phase = phase;
        prior_z = anchor.print_z;
    }
    std::unordered_map<PlanId, const TowerPurgeDemand *> demands;
    std::unordered_map<PlanId, const TowerAuxiliaryPurgeDemand *> auxiliary_demands;
    struct PurgeBudget { PlanId transaction_id; unsigned filament_id; double required_volume; };
    std::unordered_map<PlanId, PurgeBudget> budgets;
    std::map<PlanId, unsigned> transaction_targets;
    for (const auto &demand : input.demands) {
        check_cancel();
        const auto anchor = anchors.find(demand.before_event_id);
        if (!demand.id || !demand.transaction_id || anchor == anchors.end() ||
            !std::isfinite(demand.required_volume) || demand.required_volume < 0. ||
            (demand.required_volume == 0. && anchor->second->kind != TowerAnchorKind::Source) ||
            demand.filament_id != anchor->second->filament_id || !materials.count(demand.filament_id))
            return fail(PlanErrorCode::InvalidTransaction, "Tower demand has no exact anchor, material or legal net budget.", demand.id, demand.filament_id);
        if (!demands.emplace(demand.id, &demand).second)
            return fail(PlanErrorCode::DuplicateId, "Tower purge demand ID is repeated.", demand.id);
        budgets.emplace(demand.id, PurgeBudget{demand.transaction_id, demand.filament_id, demand.required_volume});
        const auto transaction = transaction_targets.emplace(demand.transaction_id, demand.filament_id);
        if (!transaction.second && transaction.first->second != demand.filament_id)
            return fail(PlanErrorCode::InvalidTransaction, "One tower transaction has conflicting materials.", demand.id, demand.filament_id);
    }
    std::unordered_set<PlanId> auxiliary_targets;
    for (const auto &demand : input.auxiliary_demands) {
        check_cancel();
        const auto &target = demand.target;
        if (!demand.id || !demand.transaction_id || !target.band_id || !positive(demand.required_volume) ||
            !materials.count(target.filament_id) || target.adhesion_category < 0 || !positive(target.nozzle_diameter) ||
            target.lane >= layout.max_slots_per_group ||
            (target.kind != TowerBandKind::Interior && target.kind != TowerBandKind::OuterWall))
            return fail(PlanErrorCode::InvalidTransaction, "Auxiliary tower purge requires an exact structural-band target and positive net budget.", demand.id, target.filament_id);
        if (auto failure = validate_z_span(target.span)) return failure;
        if (!auxiliary_demands.emplace(demand.id, &demand).second ||
            !budgets.emplace(demand.id, PurgeBudget{demand.transaction_id, target.filament_id, demand.required_volume}).second ||
            !auxiliary_targets.insert(target.band_id).second)
            return fail(PlanErrorCode::DuplicateId, "Tower purge ID or auxiliary structural-band target is repeated.", demand.id, target.filament_id);
        const auto transaction = transaction_targets.emplace(demand.transaction_id, target.filament_id);
        if (!transaction.second && transaction.first->second != target.filament_id)
            return fail(PlanErrorCode::InvalidTransaction, "Primary/auxiliary segments of one tower transaction have conflicting materials.", demand.id, target.filament_id);
    }
    if (input.demands.empty() && !input.auxiliary_demands.empty())
        return fail(PlanErrorCode::InvalidReference, "Auxiliary tower feedback cannot create a tower without primary demands.");
    if (!input.enabled && (!budgets.empty() || !plan.slots.empty() || !plan.bands.empty()))
        return fail(PlanErrorCode::UnsupportedMode, "A disabled tower cannot carry automatic purge demands or geometry.");
    if (input.demands.empty() && (!plan.slots.empty() || !plan.bands.empty() || !plan.reservations.empty() || !plan.purge.empty()))
        return fail(PlanErrorCode::InvalidReference, "Tower geometry without any declared demand is not part of this planning contract.");
    if (!plan.bands.empty() && plan.layout_attempts == 0)
        return fail(PlanErrorCode::InvalidReference, "Generated tower geometry has no completed layout attempt.");
    const bool common_shell = plan.shell_slot != invalid_index;
    const bool specified_shell_category = input.shell_adhesion_category >= 0;
    if (input.independent_mixed_walls && (!input.common_shell || !specified_shell_category || input.wall_filament != invalid_tool))
        return fail(PlanErrorCode::InvalidMapping, "Independent mixed tower walls require automatic shared-wall selection with a specified material category.");
    const bool shell_expected = input.fixed_shell ? !plan.slots.empty() :
        input.common_shell && !input.independent_mixed_walls && plan.slots.size() > 1 &&
        (specified_shell_category ? std::any_of(plan.slots.begin(), plan.slots.end(), [&](const auto &slot) {
            return slot.adhesion_category == input.shell_adhesion_category;
        }) : std::all_of(plan.slots.begin(), plan.slots.end(), [&](const auto &slot) {
            return slot.adhesion_category == plan.slots.front().adhesion_category;
        }));
    if (common_shell != shell_expected || (common_shell && (plan.shell_slot >= plan.slots.size() ||
        (!input.fixed_shell && specified_shell_category && plan.slots[plan.shell_slot].adhesion_category != input.shell_adhesion_category))))
        return fail(PlanErrorCode::InvalidReference, "Shared tower perimeter has no valid material lane.");

    std::set<std::tuple<int, double, size_t>> slot_keys;
    std::vector<ExPolygons> slot_areas, interior_areas;
    for (size_t i = 0; i < plan.slots.size(); ++i) {
        const TowerSlot &slot = plan.slots[i];
        check_cancel();
        if (common_shell && !close(slot.minimum.y(), i ? plan.slots[i - 1].maximum.y() : 0.))
            return fail(PlanErrorCode::InvalidBand, "Shared tower fill partitions must have adjacent edges.");
        const auto wall = materials.find(slot.wall_filament);
        const bool shell_host = input.fixed_shell && i == plan.shell_slot;
        const unsigned selected_wall = input.wall_filament == invalid_tool ? input.shell_filament : input.wall_filament;
        if (wall == materials.end() || (!shell_host && slot.adhesion_category != wall->second->adhesion_category) ||
            (shell_host && ((selected_wall != invalid_tool && slot.wall_filament != selected_wall) ||
             (specified_shell_category && wall->second->adhesion_category != input.shell_adhesion_category) ||
             !close(slot.wall_width, wall->second->line_width))) ||
            !positive(slot.nozzle_diameter) || !positive(slot.wall_width) || !positive(slot.interior_width) ||
            (input.wall_filament != invalid_tool && (!common_shell || i == plan.shell_slot) &&
                slot.wall_filament != input.wall_filament) ||
            slot.wall_width + EPSILON < wall->second->line_width || slot.lane >= layout.max_slots_per_group ||
            !slot.minimum.allFinite() || !slot.maximum.allFinite() ||
            slot.maximum.x() - slot.minimum.x() <= 2. * slot.wall_width + slot.interior_width ||
            slot.maximum.y() - slot.minimum.y() <= 2. * slot.wall_width + slot.interior_width ||
            !close(slot.maximum.x() - slot.minimum.x(), layout.width) ||
            slot.maximum.y() - slot.minimum.y() < layout.minimum_slot_depth - EPSILON ||
            slot.maximum.y() > layout.maximum_depth + EPSILON || !close(slot.minimum.x(), 0.) || slot.minimum.y() < -EPSILON)
            return fail(PlanErrorCode::InvalidBand, "Tower slot dimensions, wall material or group identity are invalid.", 0, slot.wall_filament);
        if (!slot_keys.emplace(slot.adhesion_category, slot.nozzle_diameter, slot.lane).second)
            return fail(PlanErrorCode::DuplicateId, "Tower category/diameter/lane is repeated.");
        slot_areas.push_back(slot_rectangle(input, slot, 0.));
        interior_areas.push_back(slot_rectangle(input, slot, slot.wall_width));
    }
    for (size_t i = 0; i < plan.slots.size(); ++i) {
        check_cancel();
        for (size_t j = 0; j < i; ++j)
            if (meaningful(intersection_ex(slot_areas[i], slot_areas[j])))
                return fail(PlanErrorCode::InvalidBand, "Distinct tower slots reserve intersecting columns.");
    }

    const auto wall_layers = TowerPlanning::shaped_wall_layers(input, plan);
    std::map<PlanId, Polyline> shaped_walls;
    if (auto failure = TowerPlanning::shaped_wall_outlines(input, plan, wall_layers, shaped_walls, cancel))
        return failure;
    ExPolygons shell_outline, shell_wall_domain;
    std::vector<TowerPlanning::WallOffsets> offsets(plan.slots.size());
    // Only the main wall may carry another main wall. Offsets count for placement and chamfer support.
    std::unordered_map<PlanId, ExPolygons> wall_bodies;
    if (common_shell && shaped_walls.empty()) {
        const TowerSlot shell = TowerPlanning::wall_slot(plan, plan.shell_slot);
        shell_outline = slot_rectangle(input, shell, 0.);
        shell_wall_domain = diff_ex(shell_outline, slot_rectangle(input, shell, shell.wall_width));
    }
    const double fill_edge_height = common_shell ? TowerPlanning::common_fill_height(plan) : 0.;
    if (common_shell && !positive(fill_edge_height))
        return fail(PlanErrorCode::InvalidHeight, "Shared tower has no positive interior layer height.");
    ExPolygons shell_material_on_bed;
    std::unordered_map<PlanId, const TowerReservation *> reservations;
    for (const auto &reservation : plan.reservations) {
        check_cancel();
        if (!demands.count(reservation.demand_id) || reservation.slot >= plan.slots.size() ||
            !reservations.emplace(reservation.demand_id, &reservation).second)
            return fail(PlanErrorCode::InvalidReference, "Tower interior reservation is missing, repeated or unowned.", reservation.demand_id);
        if (auto failure = validate_z_span(reservation.span)) return failure;
        const auto &demand = *demands.at(reservation.demand_id);
        if (!close(reservation.span.top_z, anchors.at(demand.before_event_id)->print_z))
            return fail(PlanErrorCode::InvalidHeight, "Purge reservation does not end at its original anchor Z.", demand.id, demand.filament_id);
    }
    if (reservations.size() != demands.size())
        return fail(PlanErrorCode::InvalidReference, "A tower purge demand is missing its interior reservation.");

    // The source defines the permitted Z intervals independently of the
    // chosen lanes. Every live strip must carry the same model nozzle there.
    std::map<double, double> support_intervals; // end -> begin
    if (input.source_aligned_support) {
        const auto runs = TowerPlanning::source_support_runs(input, cancel);
        if (runs.empty()) return fail(PlanErrorCode::InvalidMapping, "Invalid tower source support intervals.");
        std::map<PlanId, double> bottoms;
        for (const auto &demand : input.demands)
            bottoms.emplace(demand.before_event_id, reservations.at(demand.id)->span.bottom_z);
        for (const auto &run : runs) {
            const double top = input.anchors[run.last].print_z;
            if (!close(bottoms.at(input.anchors[run.last + 1].event_id), top))
                return fail(PlanErrorCode::InvalidMapping, "Tower support does not meet its next purge.");
            support_intervals.emplace(top, input.anchors[run.first].print_z);
        }
    }

    std::unordered_map<PlanId, const TowerBand *> bands;
    std::map<std::pair<size_t, TowerBandKind>, std::vector<const TowerBand *>> chains;
    std::unordered_map<PlanId, double> purge_volumes;
    std::unordered_map<PlanId, std::vector<const TowerBand *>> demand_bands;
    std::unordered_set<PlanId> bound_auxiliary;
    std::unordered_set<PlanId> supports_upper;
    for (const TowerBand &band : plan.bands)
        supports_upper.insert(band.supporting_bands.begin(), band.supporting_bands.end());
    std::unordered_map<PlanId, Polylines> centerlines;
    std::vector<TowerPlanning::SlotCoverage> slot_coverage(plan.slots.size());
    double maximum_z = 0.;
    size_t path_points = 0;
    std::map<std::tuple<size_t, double, double>, const TowerBand *> paired_interiors;
    std::map<std::tuple<size_t, double, double>, double> interior_ends;
    std::unordered_set<PlanId> fitted_widths;
    const auto order = TowerPlanning::same_layer_support_order(input, plan);
    const auto &joined_fills = order.before;
    const auto paired_fills = TowerPlanning::same_anchor_support_targets(input, plan, joined_fills);
    std::unordered_set<PlanId> outgoing_fills;
    std::set<std::tuple<double, unsigned, PlanId>> interior_visits;
    double highest_interior_z = 0., shell_owner_interior_z = 0.;
    for (const auto &band : plan.bands)
        if (band.kind == TowerBandKind::Interior && band.slot < plan.slots.size()) {
            if (input.fixed_shell) interior_visits.emplace(band.span.top_z, band.filament_id, band.before_event_id);
            highest_interior_z = std::max(highest_interior_z, band.span.top_z);
            if (band.slot == plan.shell_slot)
                shell_owner_interior_z = std::max(shell_owner_interior_z, band.span.top_z);
            const auto key = std::make_tuple(band.slot, band.span.bottom_z, band.span.top_z);
            auto &end = interior_ends[key];
            end = std::max(end, band.filled_y_end_mm < 0. ? segment_end(TowerPlanning::interior_slot(plan, band.slot), band) : band.filled_y_end_mm);
            auto owner = paired_interiors.emplace(key, &band).first;
            if (band.interior_y_begin_mm < owner->second->interior_y_begin_mm)
                owner->second = &band;
        }
    for (const auto &band : plan.bands) {
        check_cancel();
        if (!band.id || !bands.emplace(band.id, &band).second)
            return fail(PlanErrorCode::DuplicateId, "Tower band has a zero or repeated ID.", band.id);
        const auto material = materials.find(band.filament_id);
        const auto anchor = anchors.find(band.before_event_id);
        if (band.slot >= plan.slots.size() || material == materials.end() || anchor == anchors.end() ||
            (band.kind != TowerBandKind::Interior && band.kind != TowerBandKind::OuterWall))
            return fail(PlanErrorCode::InvalidReference, "Tower band has no matching slot, material, kind or anchor.", band.id, band.filament_id);
        const TowerMaterial &mat = *material->second;
        const bool shared_wall = common_shell && band.kind == TowerBandKind::OuterWall;
        if (shared_wall && band.slot != plan.shell_slot)
            return fail(PlanErrorCode::InvalidReference, "Shared tower contains an additional lane wall.", band.id);
        if ((common_shell || layout.framework) && band.filled_y_end_mm >= 0.)
            return fail(PlanErrorCode::InvalidBand, "The selected tower structure requires full-depth partitions and a fixed wall.", band.id);
        TowerSlot slot = band.kind == TowerBandKind::OuterWall ? TowerPlanning::wall_slot(plan, band.slot) :
            TowerPlanning::fill_slot(input, plan, band);
        if (band.kind == TowerBandKind::Interior && !band.paths.empty() &&
            !close(band.paths.front().path.width, slot.interior_width)) {
            const auto fit = TowerPlanning::fitted_purge_rows(input, slot, band, mat, fill_edge_height);
            if (!fit || !close(band.paths.front().path.width, fit->width))
                return fail(PlanErrorCode::InvalidBand, "Tower purge width does not fit the nozzle or strip.", band.id);
            slot.interior_width = fit->width;
            fitted_widths.insert(band.id);
        }
        const double end = segment_end(slot, band);
        const bool segmented = band.interior_y_begin_mm != 0. || band.interior_y_end_mm != -1.;
        if (band.filled_y_end_mm != -1. && (!input.compact_structure ||
            (band.kind == TowerBandKind::OuterWall && input.wall_filament != invalid_tool) || band.span.bottom_z <= EPSILON || band.interior_y_end_mm != -1. || !std::isfinite(band.filled_y_end_mm) ||
            band.filled_y_end_mm > end || band.filled_y_end_mm - band.interior_y_begin_mm <= slot.interior_width ||
            band.filled_y_end_mm + EPSILON < std::min(end, layout.minimum_slot_depth - 2. * slot.wall_width)))
            return fail(PlanErrorCode::InvalidBand, "Tower fill tail has invalid deposited bounds.", band.id, band.filament_id);
        if (segmented && (!input.allow_shared_primary_slots || band.kind != TowerBandKind::Interior || !demands.count(band.demand_id)))
            return fail(PlanErrorCode::InvalidBand, "Only primary purge visits may partition a shared slot.", band.id);
        if (!std::isfinite(band.interior_y_begin_mm) || !std::isfinite(end) || band.interior_y_begin_mm < 0. ||
            end > interior_depth(slot) + SCALING_FACTOR || end - band.interior_y_begin_mm <= slot.interior_width)
            return fail(PlanErrorCode::InvalidBand, "Tower segment has invalid local bounds.", band.id, band.filament_id);
        const auto interval = support_intervals.upper_bound(band.span.bottom_z + EPSILON);
        const bool run_support = interval != support_intervals.end() && band.span.top_z > interval->second + EPSILON;
        if (run_support && (band.demand_id || segmented || band.span.bottom_z < interval->second - EPSILON ||
            band.span.top_z > interval->first + EPSILON || band.filament_id != input.shell_filament ||
            anchor->second->filament_id != band.filament_id || anchor->second->print_z != band.span.top_z))
            return fail(PlanErrorCode::InvalidMapping, "Tower support is not aligned to its model source.", band.id);
        const bool fixed_perimeter = input.fixed_shell && shared_wall;
        const TowerMaterial &wall_owner = *materials.at(slot.wall_filament);
        if (mat.adhesion_category != (fixed_perimeter ? wall_owner.adhesion_category : slot.adhesion_category) ||
            (fixed_perimeter && (mat.nozzle.diameter != wall_owner.nozzle.diameter || !close(mat.line_width, wall_owner.line_width) ||
             (band.filament_id != slot.wall_filament &&
              !interior_visits.count({band.span.top_z, band.filament_id, band.before_event_id})))) ||
            (band.kind == TowerBandKind::Interior && !run_support && (mat.nozzle.diameter != plan.slots[band.slot].nozzle_diameter ||
                mat.line_width > plan.slots[band.slot].interior_width + EPSILON)) ||
            (band.kind == TowerBandKind::OuterWall && mat.line_width > slot.wall_width + EPSILON) ||
            (band.kind == TowerBandKind::OuterWall && input.wall_filament != invalid_tool && band.filament_id != input.wall_filament))
            return fail(PlanErrorCode::InvalidMapping, "Tower band violates its category/diameter/wall ownership.", band.id, band.filament_id);
        if (auto failure = validate_height_policy(band.span, mat.nozzle, ModelHeightPolicy::Normal, std::nullopt)) return failure;
        if (band.span.top_z > anchor->second->print_z + EPSILON || band.paths.empty() || band.area.empty())
            return fail(PlanErrorCode::MissingPath, "Tower band has no actual geometry or is later than its anchor.", band.id, band.filament_id, band.span.top_z);
        const auto joined = joined_fills.find(band.id);
        if (joined != joined_fills.end()) {
            if (band.before_event_id != joined->second->event_id)
                return fail(PlanErrorCode::StalePlan, "Tower support lost its same-layer purge anchor.", band.id);
            if (band.filament_id != joined->second->filament_id) outgoing_fills.insert(band.id);
        } else if (!demands.count(band.demand_id)) {
            const auto first_anchor = TowerPlanning::first_structure_anchor(input, band.span.top_z);
            const auto paired = paired_interiors.find(std::make_tuple(band.slot, band.span.bottom_z, band.span.top_z));
            const TowerBand *interior = band.kind == TowerBandKind::OuterWall && paired != paired_interiors.end() ? paired->second : nullptr;
            // When the flexible partitions extend higher than the shell owner's last
            // visit, independent wall steps use its own filament at the earliest anchor.
            const auto visiting = source_at_z.find({band.span.top_z, band.filament_id});
            const bool fixed_shell_step = fixed_perimeter &&
                (interior_visits.count({band.span.top_z, band.filament_id, band.before_event_id}) ||
                 (band.filament_id == slot.wall_filament &&
                  ((first_anchor != input.anchors.end() && band.before_event_id == first_anchor->event_id) ||
                   (visiting != source_at_z.end() && band.before_event_id == visiting->second))));
            const bool independent_shell_step = shared_wall && !fixed_perimeter && specified_shell_category &&
                highest_interior_z > shell_owner_interior_z && band.filament_id == slot.wall_filament &&
                first_anchor != input.anchors.end() && band.before_event_id == first_anchor->event_id;
            if (band.kind == TowerBandKind::OuterWall && input.wall_filament == invalid_tool &&
                !fixed_shell_step && !independent_shell_step && (!interior || interior->filament_id != band.filament_id)) {
                const bool visiting_material = input.compact_structure && interior && !demands.count(interior->demand_id) &&
                    interior->before_event_id == band.before_event_id && band.span.bottom_z > EPSILON &&
                    anchor->second->kind == TowerAnchorKind::Source && anchor->second->print_z == band.span.top_z &&
                    anchor->second->filament_id == band.filament_id && mat.nozzle.diameter == slot.nozzle_diameter;
                if (!visiting_material)
                    return fail(PlanErrorCode::InvalidMapping, "Default tower wall has no compatible material at its source visit.", band.id, band.filament_id);
            }
            PlanId expected_anchor = first_anchor == input.anchors.end() ? 0 : first_anchor->event_id;
            if (interior) expected_anchor = interior->before_event_id;
            else if (band.kind == TowerBandKind::Interior && visiting != source_at_z.end())
                expected_anchor = visiting->second;
            // A fixed independent wall can happen to share one interior span
            // while the rest of its ladder differs; its earliest anchor is legal.
            const bool independent_fixed_wall = band.kind == TowerBandKind::OuterWall && input.wall_filament != invalid_tool &&
                first_anchor != input.anchors.end() && band.before_event_id == first_anchor->event_id;
            if (band.before_event_id != expected_anchor && !fixed_shell_step && !independent_fixed_wall && !independent_shell_step) {
                // Only a continuing filament's support grid can belong to the first change at this Z.
                if (first_anchor == input.anchors.begin() || first_anchor == input.anchors.end() ||
                    !TowerPlanning::can_join_change(band, *first_anchor, *anchor->second))
                    return fail(PlanErrorCode::StalePlan, "Structural tower band changed its original scheduling anchor.", band.id, band.filament_id);
                outgoing_fills.insert(band.id);
            }
        }
        if (band.demand_id) {
            const auto demand = demands.find(band.demand_id);
            if (demand != demands.end()) {
                if (band.kind != TowerBandKind::Interior || band.filament_id != demand->second->filament_id ||
                    band.before_event_id != demand->second->before_event_id)
                    return fail(PlanErrorCode::InvalidTransaction, "Purge band differs from its owning primary demand.", band.id, band.filament_id);
                const auto &reservation = *reservations.at(band.demand_id);
                if (band.slot != reservation.slot || band.span.bottom_z < reservation.span.bottom_z - EPSILON ||
                    band.span.top_z > reservation.span.top_z + EPSILON)
                    return fail(PlanErrorCode::InvalidBand, "Purge band leaves its reserved interior span.", band.id, band.filament_id);
                if (!same_area(reservation.area, slot_rectangle(input, slot, slot.wall_width, &band)))
                    return fail(PlanErrorCode::InvalidReference, "Tower reservation differs from its placed segment.", band.demand_id);
                demand_bands[band.demand_id].push_back(&band);
            } else {
                const auto auxiliary = auxiliary_demands.find(band.demand_id);
                if (auxiliary == auxiliary_demands.end() || !bound_auxiliary.insert(band.demand_id).second)
                    return fail(PlanErrorCode::InvalidTransaction, "Auxiliary tower purge is unowned or binds more than one structural band.", band.id, band.filament_id);
                const auto &target = auxiliary->second->target;
                if (target.band_id != band.id || target.adhesion_category != slot.adhesion_category ||
                    target.nozzle_diameter != slot.nozzle_diameter || target.lane != slot.lane ||
                    target.kind != band.kind || target.filament_id != band.filament_id ||
                    target.span.bottom_z != band.span.bottom_z || target.span.top_z != band.span.top_z || target.span.height != band.span.height)
                    return fail(PlanErrorCode::StalePlan, "Auxiliary tower feedback no longer matches its exact structural-band target.", band.id, band.filament_id);
            }
        }

        const auto budget = budgets.find(band.demand_id);
        const bool has_purge = budget != budgets.end() && budget->second.required_volume > 0.;
        const bool bed = band.span.bottom_z <= EPSILON;
        auto &wall_tracks = offsets[band.slot];
        const bool has_offsets = band.kind == TowerBandKind::OuterWall && layout.brim_width != 0. && (bed || layout.chamfer);
        if (has_offsets) {
            if (auto failure = TowerPlanning::wall_offsets(layout, plan, band, wall_tracks)) return failure;
        }
        const double brim_width = has_offsets && bed ? wall_tracks.brim.width() : 0.;
        double brim_volume = 0.;
        const size_t expected_offsets = has_offsets ? wall_tracks.paths.size() : 0;
        size_t offset_index = 0;
        double volume = 0., purge = 0.;
        bool past_purge_prefix = false;
        Polygons swept;
        Polylines &lines = centerlines[band.id];
        for (const auto &part : band.paths) {
            check_cancel();
            const auto &path = part.path;
            if (path_points > layout.max_path_points || path.polyline.points.size() > layout.max_path_points - path_points)
                return fail(PlanErrorCode::InvalidBand, "Actual tower geometry exceeds its path-point budget.", band.id, band.filament_id);
            path_points += path.polyline.points.size();
            if (path.polyline.points.size() < 2 || path.has_path3() || !path.polyline.fitting_result.empty() ||
                path.is_force_no_extrusion() || path.role() != erWipeTower || !positive(path.length()) ||
                !positive(path.width) || !positive(path.height) || !positive(path.mm3_per_mm) ||
                !close(path.height, band.span.height) ||
                !close(path.width, band.kind == TowerBandKind::OuterWall ? slot.wall_width : slot.interior_width))
                return fail(PlanErrorCode::MissingPath, "Tower path lacks finite planar extrusion with its real width/height.", band.id, band.filament_id);
            try {
                const Flow flow(path.width, path.height, float(mat.nozzle.diameter));
                if (!same_volume(path.mm3_per_mm, flow.mm3_per_mm()) || !positive(flow.spacing()))
                    return fail(PlanErrorCode::InvalidHeight, "Tower path volume differs from its actual Flow cross-section.", band.id, band.filament_id);
            } catch (const FlowError &) {
                return fail(PlanErrorCode::InvalidHeight, "Tower path cannot form its declared actual Flow.", band.id, band.filament_id);
            }
            if (!is_wall_offset(part.kind) && offset_index != 0)
                return fail(PlanErrorCode::InvalidBand, "Tower offsets must follow the complete wall.", band.id);
            switch (part.kind) {
            case TowerPathKind::Brim:
            case TowerPathKind::Chamfer:
                if (bed != (part.kind == TowerPathKind::Brim) || lines.empty() || offset_index >= expected_offsets ||
                    path.polyline.points != wall_tracks.paths[offset_index].points)
                    return fail(PlanErrorCode::InvalidBand, "Unexpected or repeated tower brim or chamfer path.", band.id);
                if (offset_index++ == 0) wall_bodies.emplace(band.id, union_ex(swept));
                if (bed) brim_volume += path.total_volume() * mat.extrusion_multiplier;
                break;
            case TowerPathKind::Purge:
                if (!has_purge ||
                    (band.kind == TowerBandKind::OuterWall && !auxiliary_demands.count(band.demand_id)) || past_purge_prefix)
                    return fail(PlanErrorCode::InvalidTransaction, "Tower purge must be an explicitly budgeted prefix; wall purge requires auxiliary feedback.", band.id, band.filament_id);
                purge += path.total_volume() * mat.extrusion_multiplier;
                break;
            case TowerPathKind::SupportFill:
            case TowerPathKind::MaterialContact:
            case TowerPathKind::FinishFill:
                if (band.kind != TowerBandKind::Interior)
                    return fail(PlanErrorCode::InvalidReference, "Interior fill is attached to a wall ladder.", band.id);
                if ((part.kind == TowerPathKind::SupportFill && has_purge) ||
                    (part.kind == TowerPathKind::FinishFill && !has_purge))
                    return fail(PlanErrorCode::InvalidReference, "Tower filler purpose disagrees with its reserved/non-reserved band.", band.id);
                break;
            case TowerPathKind::OuterWall:
                if (band.kind != TowerBandKind::OuterWall)
                    return fail(PlanErrorCode::InvalidReference, "Independent wall path is attached to an interior band.", band.id);
                break;
            default:
                return fail(PlanErrorCode::InvalidReference, "Unknown tower path purpose.", band.id);
            }
            past_purge_prefix |= part.kind != TowerPathKind::Purge;
            volume += path.total_volume();
            if (expected_offsets != 0) path.polygons_covered_by_width(swept, 0.f);
            if (!is_wall_offset(part.kind)) lines.push_back(path.polyline);
        }
        if (offset_index != expected_offsets || !close(brim_width, band.brim_width) ||
            !same_volume(brim_volume, band.brim_volume))
            return fail(PlanErrorCode::InvalidBand, "Tower wall offsets or adhesion volume are incomplete.", band.id);
        const ExPolygons &body = offset_index ? wall_bodies.at(band.id) : band.area;
        if (!positive(volume) || has_purge != (purge > 0.) || !same_volume(volume, band.geometric_volume) ||
            !same_volume(volume * mat.extrusion_multiplier, band.effective_volume) || !same_volume(purge, band.purge_volume))
            return fail(PlanErrorCode::InvalidTransaction, "Tower path, effective-volume or purge-only accounting disagrees.", band.id, band.filament_id);
        for (size_t part = 1; part < lines.size(); ++part)
            if (lines[part - 1].last_point() != lines[part].first_point())
                return fail(PlanErrorCode::MissingPath, "Tower purge/filler split lost its original path continuity.", band.id, band.filament_id);
        const ExPolygons &column = shared_wall ? shell_outline : slot_areas[band.slot];
        auto &coverage = slot_coverage[band.slot];
        const bool matches_sweep = expected_offsets != 0
            ? same_area(union_ex(swept), band.area)
            : same_area(coverage.sweep(band), band.area);
        if (!matches_sweep ||
            ((!common_shell || (shared_wall && shaped_walls.empty())) && outside(body, column)))
            return fail(PlanErrorCode::InvalidReference, "Tower swept coverage differs from its paths or leaves the slot.", band.id, band.filament_id);
        if (band.support_driven && (layout.framework || !input.use_purge_as_support || !band.sparse_structure || band.kind != TowerBandKind::Interior))
            return fail(PlanErrorCode::InvalidBand, "Only an optimized interior may follow actual upper extrusion.", band.id);
        if (band.spaced_pitch_mm != 0.) {
            if (band.kind != TowerBandKind::Interior || band.span.bottom_z <= EPSILON ||
                layout.purge.spacing <= 1. || !positive(band.spaced_pitch_mm))
                return fail(PlanErrorCode::InvalidBand, "Only upper tower fill may use purge spacing.", band.id);
            const Flow flow(float(slot.interior_width), float(band.span.height), float(slot.nozzle_diameter));
            if (band.spaced_pitch_mm > layout.purge.pitch(double(flow.spacing()), false) + EPSILON)
                return fail(PlanErrorCode::InvalidBand, "Tower row pitch exceeds the configured limit.", band.id);
        }
        if (band.kind == TowerBandKind::OuterWall && band.sparse_structure)
            return fail(PlanErrorCode::InvalidBand, "Tower outer walls cannot be sparse.", band.id);
        if (band.kind == TowerBandKind::Interior) {
            // In a shared tower the adjoining rasters and shell bond with the
            // natural Flow overlap. Their centerlines still belong to disjoint
            // partitions, including when their actual extrusion heights differ.
            const double spacing = TowerPlanning::fill_edge_spacing(slot, fill_edge_height);
            const ExPolygons center_domain = slot_rectangle(input, slot, slot.wall_width + 0.5 * spacing, &band, true);
            if (common_shell) {
                const double overlap = 0.5 * std::max(0., slot.interior_width - spacing);
                const ExPolygons partition = slot_rectangle(input, slot, slot.wall_width, &band);
                if (outside(band.area, offset_ex(partition, float(scale_(overlap)) + geometry_tolerance())))
                    return fail(PlanErrorCode::InvalidReference, "Shared tower fill exceeds its bonded partition.", band.id);
            }
            if (lines_outside(lines, center_domain) ||
                (!common_shell && segmented && outside(band.area, slot_rectangle(input, slot, slot.wall_width, &band))))
                return fail(PlanErrorCode::InvalidReference, "Interior extrusion leaves its assigned tower segment.", band.id, band.filament_id);
            if (band.sparse_structure) {
                if (!input.use_purge_as_support && !mat.auto_sparse_support && common_shell && specified_shell_category && mat.adhesion_category != input.shell_adhesion_category)
                    return fail(PlanErrorCode::InvalidBand, "An unqualified partition outside the shell category must support itself with dense fill.", band.id, band.filament_id);
                const double limit = TowerPlanning::tower_bridge_limit(input, mat, band.span.height);
                const TowerPathKind tail = band.paths.back().kind;
                if (!input.compact_structure || (!input.use_purge_as_support && !positive(limit)) || band.span.bottom_z <= EPSILON ||
                    (!TowerPlanning::can_thin_fill(input, tail, has_purge) &&
                        !(input.use_purge_as_support && has_purge && tail == TowerPathKind::Purge)))
                    return fail(PlanErrorCode::InvalidBand, "Sparse tower fill lacks a qualified structural band.", band.id, band.filament_id);
                // Demand-driven tracks can leave unused parts of the rectangle open.
                // The vertical pass below checks this actual path and every dependent
                // upper path against rounded deposited beads, including zero-span stock.
                const bool terminal = !supports_upper.count(band.id);
                if (band.support_driven && terminal) {
                    if (has_purge) {
                        if (band.paths.size() != 1 || tail != TowerPathKind::Purge)
                            return fail(PlanErrorCode::InvalidBand, "Terminal interior retained fill beyond its purge.", band.id);
                    } else {
                        const auto &track = band.paths.front().path.polyline;
                        const Points &rect = center_domain.front().contour.points;
                        const Line left(rect[0], rect[3]), right(rect[1], rect[2]);
                        const auto crosses = [&](const Point &a, const Point &b) {
                            return left.distance_to(a) <= geometry_tolerance() && right.distance_to(b) <= geometry_tolerance();
                        };
                        // One transverse stroke with at most one short bonding turn on each side.
                        if (band.paths.size() != 1 || track.size() != 4 ||
                            !(crosses(track.points[1], track.points[2]) || crosses(track.points[2], track.points[1])) ||
                            track.points[0].distance_to(track.points[1]) > scale_(slot.interior_width) + geometry_tolerance() ||
                            track.points[2].distance_to(track.points[3]) > scale_(slot.interior_width) + geometry_tolerance())
                            return fail(PlanErrorCode::MissingPath, "Zero-budget terminal reservation has no real side-to-side tie.", band.id);
                    }
                }
                if (!band.support_driven || (terminal && !has_purge))
                    if (const char *reason = TowerPlanning::check_sparse_footprint(input, slot, band, limit, fill_edge_height, &wall_layers))
                        return fail(PlanErrorCode::MissingPath, reason, band.id, band.filament_id);
            } else if (band.spaced_pitch_mm > slot.interior_width) {
                // Check the intended gap independently of the lower/upper bearing checks.
                const double radius = 0.5 * (band.spaced_pitch_mm - slot.interior_width);
                if (outside(center_domain, offset_ex(band.area, float(scale_(radius)) + geometry_tolerance())))
                    return fail(PlanErrorCode::MissingPath, "Tower raster has an opening wider than its purge pitch.", band.id);
            } else if (outside(center_domain, band.area))
                return fail(PlanErrorCode::MissingPath, "Dense tower foundation/contact has an actual uncovered interior hole.", band.id, band.filament_id);
        } else if (shared_wall && !shaped_walls.empty()) {
            const auto outline = shaped_walls.find(band.id);
            if (outline == shaped_walls.end() || !matches_shaped_wall(lines, outline->second))
                return fail(PlanErrorCode::InvalidBand, "The shared tower must follow its configured perimeter exactly once.", band.id);
        } else {
            if (lines.front().first_point() != lines.back().last_point())
                return fail(PlanErrorCode::MissingPath, "Independent wall purge/filler segments do not form a closed loop.", band.id, band.filament_id);
            const bool tapered = band.filled_y_end_mm >= 0.;
            const auto interior = interior_ends.find({band.slot, band.span.bottom_z, band.span.top_z});
            if (tapered && (interior == interior_ends.end() || interior->second > band.filled_y_end_mm + SCALING_FACTOR))
                return fail(PlanErrorCode::InvalidBand, "Tower wall enters its paired deposited interior.", band.id, band.filament_id);
            const ExPolygons wall_domain = shared_wall ? shell_wall_domain :
                tapered ? diff_ex(slot_rectangle(input, slot, 0., &band, true), slot_rectangle(input, slot, slot.wall_width, &band, true)) :
                diff_ex(slot_areas[band.slot], interior_areas[band.slot]);
            if (lines_outside(lines, wall_domain))
                return fail(PlanErrorCode::InvalidReference, "Wall centerlines enter the reserved interior.", band.id, band.filament_id);
            const ExPolygons wall_center = slot_rectangle(input, slot, 0.5 * slot.wall_width, &band, true);
            Polyline required_wall(wall_center.front().contour.points);
            required_wall.points.push_back(required_wall.points.front());
            if (shared_wall) {
                double length = 0.;
                for (const auto &line : lines) length += line.length();
                if (std::abs(length - required_wall.length()) > geometry_tolerance() * (lines.size() + 4))
                    return fail(PlanErrorCode::InvalidBand, "Shared tower perimeter must be extruded exactly once.", band.id);
            }
            if (lines_outside(Polylines{std::move(required_wall)}, body))
                return fail(PlanErrorCode::MissingPath, "Independent tower wall does not close around its reserved column.", band.id, band.filament_id);
        }
        if (auto error = TowerPlanning::check_bed_boundary(band, input.bed_area)) return error;
        if (common_shell && band.span.bottom_z <= EPSILON &&
            mat.adhesion_category == materials.at(plan.slots[plan.shell_slot].wall_filament)->adhesion_category)
            shell_material_on_bed.insert(shell_material_on_bed.end(), body.begin(), body.end());
        purge_volumes[band.demand_id] += purge;
        chains[{band.slot, band.kind}].push_back(&band);
        coverage.add(band);
        maximum_z = std::max(maximum_z, band.span.top_z);
    }

    std::unordered_map<PlanId, TowerPlanning::BridgeBearings> rounded_bearings, fitted_bearings;
    const auto contact_bands = TowerPlanning::contact_bands(input, bands);
    for (auto &entry : chains) {
        check_cancel();
        auto &chain = entry.second;
        std::sort(chain.begin(), chain.end(), [](const TowerBand *a, const TowerBand *b) {
            return std::tie(a->span.bottom_z, a->interior_y_begin_mm) < std::tie(b->span.bottom_z, b->interior_y_begin_mm);
        });
        const TowerSlot slot = entry.first.second == TowerBandKind::OuterWall ? TowerPlanning::wall_slot(plan, entry.first.first) :
            TowerPlanning::interior_slot(plan, entry.first.first);
        double top = 0., next_y = 0.;
        const TowerBand *previous = nullptr;
        for (const TowerBand *band : chain) {
            const bool same_layer = previous && band->span.bottom_z == previous->span.bottom_z;
            if (same_layer) {
                if (band->kind != TowerBandKind::Interior || band->span.top_z != top ||
                    anchors.at(previous->before_event_id) > anchors.at(band->before_event_id))
                    return fail(PlanErrorCode::InvalidBand, "Tower segments disagree on height or source visit order.", band->id);
            } else {
                if (!close(band->span.bottom_z, top) || (previous && std::abs(next_y - interior_depth(slot)) > SCALING_FACTOR))
                    return fail(PlanErrorCode::InvalidHeight, "Tower ladder has a gap or repeated deposited volume.", band->id);
                next_y = 0.;
                top = band->span.top_z;
            }
            if (std::abs(band->interior_y_begin_mm - next_y) > SCALING_FACTOR)
                return fail(PlanErrorCode::InvalidBand, "Tower segments overlap or leave part of their layer empty.", band->id);
            next_y = segment_end(slot, *band);
            previous = band;
            std::unordered_set<PlanId> supports;
            ExPolygons lower_area;
            bool material_contact = false;
            bool continuous_contact = false;
            bool sparse_lower = false;
            bool fitted = fitted_widths.count(band->id) != 0;
            bool split_purge = band->sparse_structure && contact_bands.count(band->id);
            for (PlanId support_id : band->supporting_bands) {
                const auto lower = bands.find(support_id);
                if (!supports.insert(support_id).second || lower == bands.end() || lower->second->slot != band->slot ||
                    lower->second->kind != band->kind || !close(lower->second->span.top_z, band->span.bottom_z))
                    return fail(PlanErrorCode::InvalidReference, "Tower band references a duplicate, future or unrelated supporting band.", band->id, band->filament_id);
                if (band->kind == TowerBandKind::OuterWall) {
                    const double end = band->filled_y_end_mm < 0. ? interior_depth(slot) : band->filled_y_end_mm;
                    const double below = lower->second->filled_y_end_mm < 0. ? interior_depth(slot) : lower->second->filled_y_end_mm;
                    if (band->paths.back().kind == TowerPathKind::Chamfer) {
                        Polylines chamfer;
                        for (const auto &path : band->paths)
                            if (path.kind == TowerPathKind::Chamfer) chamfer.push_back(path.path.polyline);
                        if (lines_outside(chamfer, lower->second->area))
                            return fail(PlanErrorCode::InvalidBand, "Tower chamfer lacks deposited support on the lower wall.", band->id);
                    }
                    const double step = below - end;
                    if (step < -SCALING_FACTOR || step > std::min(0.25 * slot.wall_width, 0.5 * band->span.height) + SCALING_FACTOR)
                        return fail(PlanErrorCode::InvalidBand, "Tower rear wall lacks its required overlap on the lower loop.", band->id);
                }
                sparse_lower |= lower->second->sparse_structure || lower->second->spaced_pitch_mm > 0.;
                fitted |= fitted_widths.count(support_id) != 0;
                split_purge |= lower->second->sparse_structure && contact_bands.count(support_id);
                const auto wall = wall_bodies.find(support_id);
                const auto &support = wall == wall_bodies.end() ? lower->second->area : wall->second;
                lower_area.insert(lower_area.end(), support.begin(), support.end());
                const double actual_end = band->filled_y_end_mm < 0. ? next_y : band->filled_y_end_mm;
                const double lower_end = lower->second->filled_y_end_mm < 0. ? segment_end(slot, *lower->second) : lower->second->filled_y_end_mm;
                if (lower->second->filament_id != band->filament_id &&
                    std::min(actual_end, lower_end) >
                        std::max(band->interior_y_begin_mm, lower->second->interior_y_begin_mm) + SCALING_FACTOR) {
                    material_contact = true;
                    continuous_contact |= TowerPlanning::requires_solid_contact(input, *lower->second, *band);
                }
            }
            if (close(band->span.bottom_z, 0.)) {
                if (!supports.empty()) return fail(PlanErrorCode::InvalidReference, "Bed-facing tower band claims an earlier support.", band->id);
            } else if (fitted || sparse_lower || band->sparse_structure || band->spaced_pitch_mm > 0.) {
                if (fitted && (continuous_contact || (!sparse_lower && !band->sparse_structure &&
                    lines_outside(centerlines.at(band->id), union_ex(lower_area)))))
                    return fail(PlanErrorCode::InvalidBand, "Fitted purge lacks a compatible deposited foundation.", band->id);
                const bool split_bearings = fitted || plan.purge_grid;
                std::vector<const TowerPlanning::BridgeBearings *> deposited;
                for (PlanId support_id : band->supporting_bands) {
                    auto found = (split_bearings ? fitted_bearings : rounded_bearings).try_emplace(support_id);
                    if (found.second) found.first->second = TowerPlanning::rounded_bridge_bearings(
                        *bands.at(support_id), cancel, split_bearings ? &layout : nullptr);
                    deposited.push_back(&found.first->second);
                }
                double longest = 0.;
                if (const char *reason = TowerPlanning::check_emitted_bridge_support(input, *band, deposited,
                    continuous_contact || !sparse_lower, longest, cancel, split_purge || split_bearings))
                    return fail(PlanErrorCode::InvalidBand, reason, band->id, band->filament_id);
                if (!close(longest, band->max_unsupported_mm))
                    return fail(PlanErrorCode::InvalidBand, "Tower bridge measurement differs from actual lower extrusion.", band->id);
            } else if (supports.empty() || lines_outside(centerlines.at(band->id), union_ex(lower_area))) {
                return fail(PlanErrorCode::InvalidReference, "Tower band lacks actual deposited support at its bottom Z.",
                    band->id, band->filament_id, band->span.bottom_z);
            }
            if ((!sparse_lower && band->max_unsupported_mm != 0.) || (continuous_contact && band->sparse_structure) ||
                (material_contact && band->spaced_pitch_mm > 0.))
                return fail(PlanErrorCode::InvalidBand, "Tower lattice disagrees with its contact surface or lower geometry.", band->id);
            for (const auto &part : band->paths)
                if (part.kind != TowerPathKind::Purge && part.kind != TowerPathKind::OuterWall && !is_wall_offset(part.kind) &&
                    (part.kind == TowerPathKind::MaterialContact) != material_contact)
                    return fail(PlanErrorCode::InvalidReference, "Tower contact/filler purpose differs from its actual supporting material.", band->id, band->filament_id);
        }
        if (std::abs(next_y - interior_depth(slot)) > SCALING_FACTOR)
            return fail(PlanErrorCode::InvalidBand, "Tower segments do not cover the final layer.", chain.back()->id);
    }
    for (size_t slot = 0; slot < plan.slots.size(); ++slot) {
        const auto interior = chains.find({slot, TowerBandKind::Interior});
        const auto wall = chains.find({common_shell ? plan.shell_slot : slot, TowerBandKind::OuterWall});
        if (interior == chains.end() || wall == chains.end() ||
            !close(common_shell ? highest_interior_z : interior->second.back()->span.top_z, wall->second.back()->span.top_z))
            return fail(PlanErrorCode::MissingPath, "Tower perimeter does not cover the required interior heights.");
    }
    if (input.per_layer_shell && common_shell) {
        const auto &walls = chains.at({plan.shell_slot, TowerBandKind::OuterWall});
        for (const auto &[z, filament, anchor] : interior_visits) {
            const auto step = std::lower_bound(walls.begin(), walls.end(), z - EPSILON,
                [](const TowerBand *wall, double height) { return wall->span.top_z < height; });
            if (step == walls.end() || !close((*step)->span.top_z, z))
                return fail(PlanErrorCode::NoLegalBandCover, "A per-layer common perimeter misses an actual tower layer.", anchor, filament, z);
        }
    }
    // The wall and compatible partitions must make a connected base themselves,
    // even with all incompatible bed-facing paths removed.
    if (common_shell && offset_ex(union_ex(shell_material_on_bed), -geometry_tolerance()).size() != 1)
        return fail(PlanErrorCode::MissingPath, "Shared tower wall and its compatible bed-facing fill are disconnected.");
    // The disjoint partitions and the width/spacing domains above bound every
    // wall/fill joint without comparing every pair of bands on the plate.
    for (const auto &entry : demands) {
        check_cancel();
        const auto found = demand_bands.find(entry.first);
        if (found == demand_bands.end()) return fail(PlanErrorCode::MissingPath, "Reserved tower demand has no actual purge band.", entry.first);
        const auto &reservation = *reservations.at(entry.first);
        auto &owned = found->second;
        std::sort(owned.begin(), owned.end(), [](const TowerBand *a, const TowerBand *b) { return a->span.bottom_z < b->span.bottom_z; });
        double top = reservation.span.bottom_z;
        for (const TowerBand *band : owned) {
            if (!close(band->span.bottom_z, top))
                return fail(PlanErrorCode::MissingPath, "Purge segments have a gap or overlap within their reservation.", entry.first);
            top = band->span.top_z;
        }
        if (!close(top, reservation.span.top_z))
            return fail(PlanErrorCode::MissingPath, "Actual purge bands do not cover their reserved vertical interval.", entry.first);
    }
    std::unordered_set<PlanId> ledgers;
    if (bound_auxiliary.size() != auxiliary_demands.size())
        return fail(PlanErrorCode::StalePlan, "An auxiliary purge target is absent from the completed structural bands.");
    for (const auto &ledger : plan.purge) {
        check_cancel();
        const auto demand = budgets.find(ledger.demand_id);
        if (demand == budgets.end() || !ledgers.insert(ledger.demand_id).second ||
            !std::isfinite(ledger.actual_volume) || ledger.actual_volume < 0. ||
            (demand->second.required_volume == 0.) != (ledger.actual_volume == 0.) ||
            ledger.transaction_id != demand->second.transaction_id ||
            !same_volume(ledger.required_volume, demand->second.required_volume) ||
            !same_volume(ledger.actual_volume, purge_volumes[ledger.demand_id]) ||
            ledger.actual_volume + EPSILON < demand->second.required_volume)
            return fail(PlanErrorCode::InvalidTransaction, "Tower demand ledger is repeated, incomplete or not backed by actual purge paths.", ledger.demand_id);
    }
    if (ledgers.size() != budgets.size()) return fail(PlanErrorCode::InvalidTransaction, "A primary/auxiliary tower demand has no exactly-once purge ledger.");
    ExPolygons complete_area;
    for (const auto &slot : slot_coverage) complete_area.insert(complete_area.end(), slot.area.begin(), slot.area.end());
    if (!same_area(union_ex(complete_area), plan.footprint) || !close(maximum_z, plan.maximum_z))
        return fail(PlanErrorCode::InvalidReference, "Tower final footprint/maximum Z differs from actual deposited paths.");

    std::unordered_map<PlanId, size_t> scheduled_bands, scheduled_anchors;
    size_t next_anchor = 0;
    size_t layer_start = 0;
    PlanId visit_anchor = 0, visit_leader = 0;
    prior_z = 0.;
    for (size_t index = 0; index < plan.schedule.size(); ++index) {
        check_cancel();
        const auto &event = plan.schedule[index];
        if (bool(event.anchor_id) == bool(event.band_id) || !std::isfinite(event.print_z) || event.print_z < prior_z)
            return fail(PlanErrorCode::InvalidEvent, "Tower schedule has ambiguous identity or reverses actual Z.");
        if (event.print_z != prior_z) layer_start = index;
        if (event.anchor_id || index == layer_start || plan.schedule[index - 1].filament_id != event.filament_id)
            visit_anchor = 0;
        prior_z = event.print_z;
        if (event.anchor_id) {
            visit_leader = 0;
            if (next_anchor >= input.anchors.size() || event.anchor_id != input.anchors[next_anchor].event_id ||
                event.print_z != input.anchors[next_anchor].print_z || event.filament_id != input.anchors[next_anchor].filament_id)
                return fail(PlanErrorCode::InvalidEvent, "Tower scheduling changed, repeated or omitted a source anchor.", event.anchor_id);
            scheduled_anchors.emplace(event.anchor_id, index);
            ++next_anchor;
        } else {
            const auto band = bands.find(event.band_id);
            const auto joined = joined_fills.find(event.band_id);
            if (band == bands.end() || !scheduled_bands.emplace(event.band_id, index).second ||
                event.filament_id != band->second->filament_id)
                return fail(PlanErrorCode::InvalidEvent, "Tower scheduled band differs from its actual task or repeats it.", event.band_id);
            double expected_z = joined == joined_fills.end() ? band->second->span.top_z : joined->second->print_z;
            if (const auto tail = order.after.find(event.band_id); tail != order.after.end()) {
                expected_z = tail->second->print_z;
                const auto *prior = index ? &plan.schedule[index - 1] : nullptr;
                if (!prior || prior->print_z != expected_z || prior->filament_id != event.filament_id ||
                    (prior->anchor_id != tail->second->event_id && !order.after.count(prior->band_id)) ||
                    next_anchor == input.anchors.size() || input.anchors[next_anchor].event_id != band->second->before_event_id)
                    return fail(PlanErrorCode::InvalidEvent, "Trailing tower support left its source visit.", event.band_id);
            }
            if (const auto peer = paired_fills.find(event.band_id); peer != paired_fills.end()) {
                if (visit_leader != peer->second->id)
                    return fail(PlanErrorCode::InvalidEvent, "Paired tower support is outside its visit.", event.band_id);
                expected_z = peer->second->span.top_z;
            } else visit_leader = event.band_id;
            if (event.print_z != expected_z)
                return fail(PlanErrorCode::InvalidEvent, "Tower scheduled band differs from its actual height.", event.band_id);
            const bool leader = order.leaders.count(event.band_id) != 0;
            if (leader || demands.count(band->second->demand_id)) {
                if (next_anchor == input.anchors.size() || input.anchors[next_anchor].event_id != band->second->before_event_id)
                    return fail(PlanErrorCode::InvalidTransaction, "Tower band entered a different source visit.", event.band_id);
                if (leader || band->second->purge_volume > 0.) visit_anchor = band->second->before_event_id;
            }
            if (joined != joined_fills.end() && !outgoing_fills.count(event.band_id) &&
                visit_anchor != joined->second->event_id)
                return fail(PlanErrorCode::InvalidEvent, "Joined tower support is outside its assigned visit.", event.band_id);
            if (outgoing_fills.count(event.band_id)) {
                const PlanId change = band->second->before_event_id;
                if (!layer_start || index == layer_start || next_anchor == input.anchors.size() ||
                    input.anchors[next_anchor].event_id != change || index + 1 == plan.schedule.size())
                    return fail(PlanErrorCode::InvalidEvent, "Outgoing tower fill is outside its change.", event.band_id);
                if (!outgoing_fills.count(plan.schedule[index - 1].band_id)) {
                    const auto &previous = plan.schedule[layer_start - 1];
                    if (!previous.anchor_id || previous.filament_id != event.filament_id ||
                        anchors.at(previous.anchor_id)->kind != TowerAnchorKind::Source ||
                        !std::all_of(plan.schedule.begin() + layer_start, plan.schedule.begin() + index,
                            [&](const auto &e) { return e.anchor_id && e.filament_id == event.filament_id; }))
                        return fail(PlanErrorCode::InvalidEvent, "Outgoing tower fill interrupted a source run.", event.band_id);
                }
                const auto &next = plan.schedule[index + 1];
                const auto purge = bands.find(next.band_id);
                if (!outgoing_fills.count(next.band_id) && (purge == bands.end() ||
                    purge->second->before_event_id != change || purge->second->purge_volume <= 0. ||
                    next.filament_id != input.anchors[next_anchor].filament_id))
                    return fail(PlanErrorCode::InvalidEvent, "Outgoing tower fill must precede the incoming purge.", event.band_id);
            }
        }
    }
    if (next_anchor != input.anchors.size() || scheduled_bands.size() != bands.size())
        return fail(PlanErrorCode::MissingPath, "Tower final schedule omits original anchors or generated bands.");
    for (const auto &band : plan.bands) {
        if (scheduled_bands.at(band.id) >= scheduled_anchors.at(band.before_event_id))
            return fail(PlanErrorCode::InvalidEvent, "Tower band is not before its declared source anchor.", band.id, band.filament_id);
        for (PlanId support : band.supporting_bands)
            if (scheduled_bands.at(support) >= scheduled_bands.at(band.id))
                return fail(PlanErrorCode::InvalidEvent, "Tower band executes before its actual support.", band.id, band.filament_id);
        if (demands.count(band.demand_id) && !close(band.span.top_z, anchors.at(band.before_event_id)->print_z))
            return fail(PlanErrorCode::InvalidEvent, "Tower purge is not at its original material-use anchor Z.", band.id, band.filament_id);
    }
    if (plan.signature.empty() || plan.signature != TowerPlanning::signature(input, plan))
        return fail(PlanErrorCode::StalePlan, "Tower canonical signature differs from its current source and geometry.");
    check_cancel();
    return check_tower_obstacles(plan, input.obstacles, nullptr, cancel);
}

ValidationResult validate_multi_diameter_tower_plan(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &plan, const std::function<void()> &cancel)
{
    auto error = validate_tower_plan(input, plan, cancel);
    if (error && error->tower_order_failure == TowerOrderFailure::BedBoundary)
        error->outside_bed_preview = execution_tower_preview(input.layout, plan);
    return error;
}

} // namespace Slic3r::MultiDiameter
