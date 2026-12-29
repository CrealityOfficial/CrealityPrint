#include "WipeTowerMultiDiameterSupport.hpp"
#include "WipeTowerCornerRibs.hpp"
#include "WipeTowerCone.hpp"
#include "../GCode/WipeTower.hpp"
#include "WipeTowerSparseGrid.hpp"
#include "WipeTowerStart.hpp"
#include "../ClipperUtils.hpp"
#include "../Flow.hpp"
#include "../GCodeWriter.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace Slic3r::MultiDiameter::TowerPlanning {
namespace {

Point placed(const TowerLayout &layout, double x, double y)
{
    const double angle = layout.rotation_degrees * M_PI / 180.;
    const double c = std::cos(angle), s = std::sin(angle);
    return Point::new_scale(layout.origin.x() + c * x - s * y,
                            layout.origin.y() + s * x + c * y);
}

std::pair<double, double> interior_y_bounds(const TowerSlot &slot, const TowerBand &band)
{
    const double origin = slot.minimum.y() + slot.wall_width;
    return {origin + band.interior_y_begin_mm, band.interior_y_end_mm == -1. ?
        slot.maximum.y() - slot.wall_width : origin + band.interior_y_end_mm};
}

ExPolygons interior_rectangle(const TowerLayout &layout, const TowerSlot &slot, const TowerBand &band)
{
    const double x0 = slot.minimum.x() + slot.wall_width;
    const double x1 = slot.maximum.x() - slot.wall_width;
    const auto [y0, y1] = interior_y_bounds(slot, band);
    Polygon polygon({placed(layout, x0, y0), placed(layout, x1, y0),
                     placed(layout, x1, y1), placed(layout, x0, y1)});
    return {ExPolygon(std::move(polygon))};
}

double purge_cut(double required, double effective_per_mm)
{
    return std::max(double(SCALED_EPSILON), scale_(required / effective_per_mm) + 2.);
}

void add_path(TowerBand &band, TowerPathKind kind, Polyline polyline,
              const Flow &flow, double multiplier)
{
    if (polyline.points.size() < 2 || polyline.length() <= 0.)
        return;
    ExtrusionPath path(erWipeTower, flow.mm3_per_mm(), flow.width(), flow.height());
    path.polyline = std::move(polyline);
    const double geometric = path.total_volume();
    band.geometric_volume += geometric;
    band.effective_volume += geometric * multiplier;
    if (kind == TowerPathKind::Purge)
        band.purge_volume += geometric * multiplier;
    else if (kind == TowerPathKind::Brim)
        band.brim_volume += geometric * multiplier;
    band.paths.push_back({kind, std::move(path)});
}

} // namespace

TowerSlot wall_slot(const MultiDiameterTowerPlan &plan, size_t index)
{
    if (plan.shell_slot == invalid_index)
        return plan.slots.at(index);
    TowerSlot shell = plan.slots.at(plan.shell_slot);
    shell.minimum = plan.slots.front().minimum;
    shell.maximum = plan.slots.back().maximum;
    return shell;
}

ShellWallLayers shaped_wall_layers(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan)
{
    ShellWallLayers layers;
    if (plan.shell_slot != invalid_index && input.layout.shaped_wall())
        for (const TowerBand &band : plan.bands)
            if (band.kind == TowerBandKind::OuterWall && std::isfinite(band.span.top_z))
                layers.emplace(band.span.top_z, &band);
    return layers;
}

Polygon shell_contour(const TowerSlot &shell, const TowerLayout &layout, float base_height, float z, float first_z, float top_z,
                      const Polygon &previous, double levels)
{
    const float width = float(shell.wall_width);
    const Vec2f inset = Vec2f::Constant(0.5f * width);
    const Vec2f minimum = shell.minimum.cast<float>() + inset, maximum = shell.maximum.cast<float>() - inset;
    const double max_step = scale_(0.4 * width) * levels;
    Polygon loop;
    if (layout.cone_angle > 0.) {
        // Even at 90 degrees the cone cannot extend farther than the remaining height.
        if (!std::isfinite(top_z) || top_z >= unscale<double>(std::numeric_limits<coord_t>::max()) / 4.)
            return {};
        const Vec2f size = (shell.maximum - shell.minimum).cast<float>();
        loop = WipeTowerCone::contour(minimum, maximum, size.x(), top_z, size.y(), float(layout.cone_angle), z);
        if (loop.size() == 4 && previous.size() > 4) {
            // The requested arc has disappeared. Flatten the last supported
            // arc progressively until a straight wall can land on it.
            const coord_t lo = scaled(minimum).y(), hi = scaled(maximum).y();
            const BoundingBox bounds = get_extents(previous);
            if (std::max(lo - bounds.min.y(), bounds.max.y() - hi) > max_step) {
                loop = previous;
                for (auto &pt : loop.points)
                    pt.y() = std::clamp(pt.y(), lo, hi);
            } else
                return loop;
        }
    } else {
        loop = WipeTowerCornerRibs::contour(minimum, maximum, width, base_height, float(*layout.corner_rib_length),
                                            z, first_z, top_z, layout.fillet_wall);
        if (!loop.is_valid()) return {};
    }
    if (!previous.empty()) {
        // Keep the entire next centreline on the lower bead, even on a
        // short tower where the native taper would move corners too far.
        if (loop.size() == previous.size()) {
            double distance = 0.;
            for (size_t i = 0; i < loop.size(); ++i)
                distance = std::max(distance, (loop.points[i] - previous.points[i]).cast<double>().norm());
            if (distance > max_step)
                for (size_t i = 0; i < loop.size(); ++i)
                    loop.points[i] = previous.points[i] +
                        Point(Vec2d((loop.points[i] - previous.points[i]).cast<double>() * (max_step / distance)));
        } else {
            loop = previous;
        }
    }
    return loop;
}

ValidationResult first_layer_brim(const TowerLayout &layout, const MultiDiameterTowerPlan &plan,
    size_t index, float height, float top, WallOffsets &offsets)
{
    offsets = {};
    auto &paths = offsets.paths;
    if (layout.brim_width == 0.) return {};
    const TowerSlot slot = wall_slot(plan, index);
    const float requested = layout.brim_width < 0. ? WipeTower::get_auto_brim_by_height(top) : float(layout.brim_width);
    if (!std::isfinite(requested) || requested < 0.f || requested > 100.f || !(height > 0.f) || !std::isfinite(top))
        return error(PlanErrorCode::InvalidBand, "Invalid first-layer tower brim dimensions.");
    offsets.brim = WipeTowerBrim::make_layout(requested, float(slot.wall_width), height);
    const auto &brim = offsets.brim;
    if (!std::isfinite(brim.spacing) || brim.spacing <= EPSILON)
        return error(PlanErrorCode::InvalidBand, "Invalid first-layer tower brim dimensions.");
    if (!brim.loops) return {};
    if (size_t(brim.loops) > layout.max_path_points / 4)
        return error(PlanErrorCode::InvalidBand, "Tower brim exceeds the path-point budget.");

    const Vec2d inset = Vec2d::Constant(0.5 * slot.wall_width);
    const Vec2d lo = slot.minimum + inset, hi = slot.maximum - inset;
    const bool shaped = plan.shell_slot != invalid_index && layout.shaped_wall();
    Polygon wall;
    if (shaped)
        wall = shell_contour(slot, layout, height, height, height, top, {});
    if (!shaped || wall.size() == 4)
        wall = Polygon::new_scale({lo, Vec2d(hi.x(), lo.y()), hi, Vec2d(lo.x(), hi.y())});
    if (!wall.is_valid()) return error(PlanErrorCode::MissingPath, "The tower wall has no valid outline.");
    wall.make_counter_clockwise();
    const Polygons loops = brim.centerlines(wall);
    if (loops.empty())
        return error(PlanErrorCode::MissingPath, "The tower brim could not be expanded from its first wall.");

    // Independent slots are aligned rectangles. Stop side tracks at the wall
    // centres so even the end caps stay out of the neighbouring slot and gap.
    const bool front = plan.shell_slot != invalid_index || index == 0;
    const bool back = plan.shell_slot != invalid_index || index + 1 == plan.slots.size();
    for (const Polygon &loop : loops) {
        if (front && back) {
            paths.push_back(loop.split_at_first_point());
            continue;
        }
        const BoundingBox box = get_extents(loop);
        const coord_t a = front ? box.min.y() : scaled(lo.y());
        const coord_t b = back ? box.max.y() : scaled(hi.y());
        const Point left(box.min.x(), a), right(box.max.x(), a), far_left(box.min.x(), b), far_right(box.max.x(), b);
        if (front)
            paths.emplace_back(Points{far_left, left, right, far_right});
        else if (back)
            paths.emplace_back(Points{right, far_right, far_left, left});
        else {
            paths.emplace_back(Points{left, far_left});
            paths.emplace_back(Points{far_right, right});
        }
    }
    // An interior independent slot has two disconnected tracks per loop.
    offsets.tracks_per_loop = paths.size() / brim.loops;
    return {};
}

void WallOffsets::taper(bool same_depth)
{
    if (paths.empty()) return;
    const int loops = brim.chamfer_loops(++level, same_depth);
    paths.resize(tracks_per_loop * loops);
}

ValidationResult wall_offsets(const TowerLayout &layout, const MultiDiameterTowerPlan &plan,
    const TowerBand &band, WallOffsets &offsets)
{
    if (band.span.bottom_z > EPSILON) {
        offsets.taper(layout.chamfer && band.filled_y_end_mm < 0.);
        return {};
    }
    if (auto failure = first_layer_brim(layout, plan, band.slot, float(band.span.height), float(plan.maximum_z), offsets))
        return failure;
    for (Polyline &path : offsets.paths)
        for (Point &p : path.points)
            p = placed(layout, unscale<double>(p.x()), unscale<double>(p.y()));
    return {};
}

ValidationResult shaped_wall_outlines(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    const ShellWallLayers &layers, std::map<PlanId, Polyline> &outlines, const std::function<void()> &cancel)
{
    if (layers.empty()) return {};
    const TowerSlot shell = wall_slot(plan, plan.shell_slot);
    const float first_z = float(layers.begin()->first), top_z = float(layers.rbegin()->first);
    const float base_height = float(layers.begin()->second->span.height);
    Polygon previous;
    size_t points = 0;
    for (const auto &[z, band] : layers) {
        if (cancel) cancel();
        Polygon loop = shell_contour(shell, input.layout, base_height, float(z), first_z, top_z, previous);
        // Preserve the rectangular wall's seam and purge split when the whole cone fits inside it.
        if (previous.empty() && loop.size() == 4) return {};
        if (!loop.is_valid())
            return error(PlanErrorCode::MissingPath, "The tower wall has no valid outline.", band->id);
        if (loop.size() + 1 > input.layout.max_path_points - points)
            return error(PlanErrorCode::InvalidBand, "Tower wall exceeds the path-point budget.", band->id);
        points += loop.size() + 1;
        Polyline &line = outlines[band->id];
        line.points.reserve(loop.size() + 1);
        for (const Point &p : loop.points)
            line.points.push_back(placed(input.layout, unscale<double>(p.x()), unscale<double>(p.y())));
        line.points.push_back(line.first_point());
        previous = std::move(loop);
    }
    return {};
}

std::optional<PurgeStartPoints> purge_start_points(const Polyline &path, double requested, bool iron)
{
    const auto &points = path.points;
    if (points.size() < 2 || (!iron && requested == 0.)) return std::nullopt;
    // Keep both pieces printable after XY/E quantization. Never extend a short
    // prefix into a corner, a different path or a structural fill.
    constexpr double min_piece = 0.01;
    const double length = unscale<double>(points[0].distance_to(points[1]));
    if (length < min_piece) return std::nullopt;
    const double inset = WipeTowerStart::offset(length, requested, 0.001);
    const double offset = inset >= min_piece ? inset : 0.;
    if (!iron && offset == 0.) return std::nullopt;
    const auto at = [&](double distance) -> Point {
        if (distance <= 0.) return points[0];
        if (distance >= length) return points[1];
        return Point(Vec2d(points[0].cast<double>() + (points[1] - points[0]).cast<double>() * (distance / length)));
    };
    const Point entry = at(offset);
    if (!iron) return PurgeStartPoints{entry, entry, entry};
    const double available = length - offset;
    const auto stroke = WipeTowerStart::ironing(available, offset, min_piece);
    const Point tip = stroke.forward == available ? points[1] : at(offset + stroke.forward);
    // The reversed prefix is already deposited. With zero offset the turn
    // stops at the original end, never beyond the printed line.
    const Point turn = at(std::max(0., offset - stroke.behind));
    return PurgeStartPoints{entry, tip, turn};
}

// Reversing the inset prefix and resuming after ironing split a straight line
// into separate strokes. Each of their endpoints must land on a lower bead.
const Points &support_points(const TowerPath &part, const TowerLayout &layout, bool split_purge, Points &scratch)
{
    const auto &line = part.path.polyline;
    if (!split_purge || part.kind != TowerPathKind::Purge) return line.points;
    const auto start = purge_start_points(line, layout.purge_start_offset, layout.purge_start_ironing);
    if (!start) return line.points;
    scratch.clear();
    scratch.push_back(line.points.front());
    if (start->entry != scratch.back()) scratch.push_back(start->entry);
    if (start->tip != scratch.back() && start->tip != line.points[1]) scratch.push_back(start->tip);
    scratch.insert(scratch.end(), line.points.begin() + 1, line.points.end());
    return scratch;
}

double common_fill_height(const MultiDiameterTowerPlan &plan)
{
    double height = std::numeric_limits<double>::infinity();
    for (const TowerBand &band : plan.bands)
        if (band.kind == TowerBandKind::Interior) height = std::min(height, band.span.height);
    return std::isfinite(height) ? height : 0.;
}

double tower_bridge_limit(const TowerPlanningInput &input, const TowerMaterial &material, double layer_height)
{
    if (!(input.bridge_limit_mm > 0.) || !std::isfinite(input.bridge_limit_mm)) return 0.;
    const double measured = material.qualified_bridge_span_mm;
    if (!std::isfinite(measured) || measured < 0.) return 0.;
    if (!material.auto_sparse_support) return std::min(input.bridge_limit_mm, measured);

    const double automatic = wipe_tower_sparse_grid_spacing(float(input.bridge_limit_mm), float(layer_height), 0.f);
    return measured > 0. ? std::min(automatic, measured) : automatic;
}

double fill_edge_spacing(const TowerSlot &slot, double common_edge_height)
{
    return common_edge_height > 0. ?
        Flow(float(slot.interior_width), float(common_edge_height), float(slot.nozzle_diameter)).spacing() : slot.interior_width;
}

TowerSlot interior_slot(const MultiDiameterTowerPlan &plan, size_t index)
{
    TowerSlot strip = plan.slots.at(index);
    if (plan.shell_slot != invalid_index) {
        // Only the first and last edges meet the perimeter in Y. Internal
        // divisions reserve adjacent strips up to exactly the same boundary.
        strip.wall_width = plan.slots.at(plan.shell_slot).wall_width;
        if (index > 0) strip.minimum.y() -= strip.wall_width;
        if (index + 1 < plan.slots.size()) strip.maximum.y() += strip.wall_width;
    }
    return strip;
}

const ExPolygons &SlotCoverage::sweep(const TowerBand &band)
{
    // Width and ordered XY points are the complete input of polygons_covered_by_width.
    const auto same_path = [](const TowerPath &a, const TowerPath &b) {
        return a.path.width == b.path.width && a.path.polyline.points == b.path.polyline.points;
    };
    for (const auto &entry : recent) {
        if (entry.source && std::equal(band.paths.begin(), band.paths.end(),
                                      entry.source->paths.begin(), entry.source->paths.end(), same_path))
            return entry.swept;
    }
    Polygons swept;
    for (const auto &part : band.paths) part.path.polygons_covered_by_width(swept, 0.f);
    auto &entry = recent[next_sweep++ % recent.size()];
    entry = {&band, union_ex(swept)};
    return entry.swept;
}

void SlotCoverage::add(const TowerBand &band)
{
    // Cache a union only if it left every vertex, hole and contour unchanged.
    for (const auto *previous : absorbed)
        if (previous && *previous == band.area) return;
    auto merged = union_ex(area, band.area);
    if (merged == area) {
        absorbed[next_area++ % absorbed.size()] = &band.area;
    } else {
        area = std::move(merged);
        absorbed.fill(nullptr);
    }
}

static ExPolygons combined_coverage(std::vector<SlotCoverage> &slots)
{
    ExPolygons all;
    for (auto &slot : slots)
        all.insert(all.end(), std::make_move_iterator(slot.area.begin()), std::make_move_iterator(slot.area.end()));
    return union_ex(all);
}

TowerSlot fill_slot(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan, const TowerBand &band)
{
    TowerSlot slot = interior_slot(plan, band.slot);
    // A lower support fills the same footprint with its own Flow. The reserved
    // slot diameter and width still describe the primary purge above it.
    if (input.source_aligned_support && !band.demand_id) {
        const auto &spec = *material(input, band.filament_id);
        slot.nozzle_diameter = spec.nozzle.diameter;
        slot.interior_width = spec.line_width;
    }
    slot.interior_width = input.layout.purge.width(slot.interior_width, band.span.bottom_z <= EPSILON);
    return slot;
}

// Keep the original strip, wall overlap and purge target. Choose the fewest
// whole rows under the nozzle cap, then fit the bead to those rows. A fixed
// cap with a rounded-up row count would overfill narrow strips.
std::optional<FittedRows> fitted_purge_rows(const TowerPlanningInput &input, const TowerSlot &slot,
    const TowerBand &band, const TowerMaterial &spec, double edge_height)
{
    if (!input.compact_structure || !input.use_purge_as_support || input.source_aligned_support ||
        input.layout.purge.flow != 1. || input.layout.purge.spacing != 1. || !(edge_height > 0.) ||
        !spec.auto_sparse_support || spec.support_profile_id.empty() || spec.nozzle.diameter != slot.nozzle_diameter ||
        band.kind != TowerBandKind::Interior || band.span.bottom_z <= EPSILON || band.sparse_structure ||
        band.spaced_pitch_mm != 0. || !(band.purge_volume > 0.) || band.filled_y_end_mm != -1.) return std::nullopt;
    const double diameter = slot.nozzle_diameter;
    const double cap = std::abs(diameter - 0.2) < EPSILON ? 0.4 :
        (std::abs(diameter - 0.4) < EPSILON || std::abs(diameter - 0.6) < EPSILON ? 0.8 : 0.);
    if (cap <= slot.interior_width) return std::nullopt;
    const auto [begin, end] = interior_y_bounds(slot, band);
    constexpr double overlap = 1. - PI / 4.;
    const double height = band.span.height;
    const double pitch = cap - height * overlap;
    if (!(pitch > 0.)) return std::nullopt;
    // One edge spacing, plus (rows - 1) spacings at the actual layer height.
    const double span = end - begin + overlap * (edge_height - height);
    const double rows = std::ceil(span / pitch);
    if (!(rows >= 4. && rows <= input.layout.max_path_points / 2)) return std::nullopt;
    const double width = span / rows + overlap * height;
    if (!(width > slot.interior_width &&
          width >= std::min(1.5 * diameter, 0.675) - EPSILON && width <= cap + EPSILON)) return std::nullopt;
    return FittedRows{size_t(rows), width};
}

double required_slot_depth(const TowerMaterial &spec, const TowerLayout &layout, double wall_width,
                           double interior_width, double height, double volume, bool first_layer)
try {
    interior_width = layout.purge.width(interior_width, first_layer);
    const double line_length = layout.width - 2. * wall_width - interior_width;
    if (!std::isfinite(line_length) || line_length <= EPSILON ||
        !std::isfinite(height) || height <= EPSILON ||
        !std::isfinite(volume) || volume < 0. || spec.extrusion_multiplier <= 0.)
        return std::numeric_limits<double>::infinity();
    const Flow flow(float(interior_width), float(height), float(spec.nozzle.diameter));
    if (flow.spacing() <= 0. || flow.mm3_per_mm() <= 0.)
        return std::numeric_limits<double>::infinity();
    // Conservative full horizontal rows. Connecting turns are real extrusion
    // too, but are not required to make the initial capacity estimate succeed.
    const double rows = std::max(2., std::ceil(volume /
        (line_length * flow.mm3_per_mm() * spec.extrusion_multiplier)));
    const double pitch = layout.purge.pitch(double(flow.spacing()), first_layer || volume == 0.);
    return 2. * wall_width + interior_width + (rows - 1.) * pitch + 4. * SCALING_FACTOR;
} catch (const FlowError &) {
    return std::numeric_limits<double>::infinity();
}

double required_wall_depth(const TowerMaterial &spec, double width,
                          double wall_width, double height, double volume)
try {
    const Flow flow(float(wall_width), float(height), float(spec.nozzle.diameter));
    const double per_mm = flow.mm3_per_mm() * spec.extrusion_multiplier;
    if (!std::isfinite(per_mm) || per_mm <= 0. || !std::isfinite(volume) || volume <= 0.)
        return std::numeric_limits<double>::infinity();
    // A rectangular wall's centreline length is 2 * (width + depth - 2*w).
    return std::max(3. * wall_width, volume / (2. * per_mm) - width + 2. * wall_width) +
        4. * SCALING_FACTOR;
} catch (const FlowError &) {
    return std::numeric_limits<double>::infinity();
}

namespace {
ValidationResult plan_structural_depths(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::unordered_map<PlanId, double> &demands, const std::function<void()> &cancel)
{
    const auto check_cancel = [&] { if (cancel) cancel(); };
    // Keep the perimeter fixed and its connecting fill full-depth up to each lane's last visit.
    if (plan.shell_slot != invalid_index || input.layout.framework) {
        for (TowerBand &band : plan.bands) band.filled_y_end_mm = -1.;
        return {};
    }
    // Interior bands are built bottom-up in each slot. Propagate the depth
    // needed at and above each band before emitting paths. No upper line will
    // need a roof over an omitted tail, including across shared Y segments.
    std::vector<double> needed_end(plan.slots.size(), 0.);
    std::map<std::pair<size_t, double>, double> interior_ends;
    for (auto it = plan.bands.rbegin(); it != plan.bands.rend(); ++it) {
        check_cancel();
        TowerBand &band = *it;
        band.filled_y_end_mm = -1.;
        if (!input.compact_structure) continue;
        const TowerMaterial *spec = material(input, band.filament_id);
        if (!spec || band.slot >= plan.slots.size() || (band.demand_id && !demands.count(band.demand_id)))
            return error(PlanErrorCode::InvalidReference, "Tower fill depth references an unknown slot, material or demand.", band.id);
        if (band.kind != TowerBandKind::Interior) continue;
        const TowerSlot &slot = plan.slots[band.slot];
        const double volume = band.demand_id ? demands.at(band.demand_id) : 0.;
        const double capacity = required_slot_depth(*spec, input.layout, slot.wall_width,
            input.source_aligned_support && !band.demand_id ? spec->line_width : slot.interior_width,
            band.span.height, volume, band.span.bottom_z <= EPSILON) - 2. * slot.wall_width;
        const auto [begin, end] = interior_y_bounds(slot, band);
        const double reserved_end = band.interior_y_begin_mm + (end - begin);
        double &above = needed_end[band.slot];
        above = std::max({above, band.interior_y_begin_mm + capacity, input.layout.minimum_slot_depth - 2. * slot.wall_width});
        // Keep the first layer dense for bed contact. Preserve the interface
        // between adjacent visits; only the final strip can have an unused end.
        if (band.span.bottom_z > EPSILON && band.interior_y_end_mm == -1. && above + EPSILON < reserved_end)
            band.filled_y_end_mm = above;
        if (input.wall_filament == invalid_tool) {
            double &end_at_z = interior_ends[{band.slot, band.span.top_z}];
            end_at_z = std::max(end_at_z, band.filled_y_end_mm < 0. ? reserved_end : band.filled_y_end_mm);
        }
    }
    if (!input.compact_structure || input.wall_filament != invalid_tool) return {};
    // Automatic walls have the same actual layer boundaries as their interior.
    // Keep room for both future deposition and explicitly budgeted wall purges.
    std::fill(needed_end.begin(), needed_end.end(), 0.);
    for (auto it = plan.bands.rbegin(); it != plan.bands.rend(); ++it) {
        check_cancel();
        if (it->kind != TowerBandKind::OuterWall) continue;
        const auto interior = interior_ends.find({it->slot, it->span.top_z});
        if (interior == interior_ends.end())
            return error(PlanErrorCode::InvalidReference, "Automatic tower wall has no paired interior.", it->id);
        const TowerSlot &slot = plan.slots[it->slot];
        double &required = needed_end[it->slot];
        required = std::max(required, interior->second);
        if (it->demand_id) {
            const TowerMaterial &spec = *material(input, it->filament_id);
            const double wall = required_wall_depth(spec, input.layout.width, slot.wall_width,
                it->span.height, demands.at(it->demand_id));
            required = std::max(required, wall - 2. * slot.wall_width);
        }
        it->filled_y_end_mm = required;
    }
    std::vector<double> previous(plan.slots.size());
    for (size_t i = 0; i < previous.size(); ++i) {
        const TowerSlot &slot = plan.slots[i];
        previous[i] = slot.maximum.y() - slot.minimum.y() - 2. * slot.wall_width;
    }
    for (TowerBand &band : plan.bands) {
        check_cancel();
        if (band.kind != TowerBandKind::OuterWall) continue;
        const TowerSlot &slot = plan.slots[band.slot];
        const double full_end = slot.maximum.y() - slot.minimum.y() - 2. * slot.wall_width;
        // Limit each step to at least three quarters of a bead of overlap
        // and a 1:2 horizontal-to-vertical slope on the rear wall.
        const double step = std::min(0.25 * slot.wall_width, 0.5 * band.span.height);
        double &last = previous[band.slot];
        last = band.span.bottom_z <= EPSILON ? full_end :
            std::min(full_end, std::max(band.filled_y_end_mm, last - step));
        band.filled_y_end_mm = last + EPSILON < full_end ? last : -1.;
    }
    return {};
}

// Adjacent open rasters must land on the same tracks, including their turns.
// Use the tightest pitch needed by this nozzle's actual layer heights. At a
// change of material or partition, keep a solid contact surface underneath.
std::unordered_map<PlanId, double> aligned_pitches(const TowerPlanningInput &input, const MultiDiameterTowerPlan &plan,
    const std::unordered_map<PlanId, const TowerBand *> &bands, const std::unordered_map<PlanId, double> &demands,
    const std::function<void()> &cancel)
{
    std::unordered_map<PlanId, double> pitches;
    const auto &purge = input.layout.purge;
    if (purge.spacing == 1.) return pitches;
    std::vector<double> limits(plan.slots.size(), std::numeric_limits<double>::infinity());
    for (const TowerBand &band : plan.bands) {
        if (cancel) cancel();
        if (band.kind != TowerBandKind::Interior || band.span.bottom_z <= EPSILON) continue;
        const auto slot = fill_slot(input, plan, band);
        const Flow flow(float(slot.interior_width), float(band.span.height), float(slot.nozzle_diameter));
        limits[band.slot] = std::min(limits[band.slot], purge.pitch(double(flow.spacing()), false));
        for (PlanId id : band.supporting_bands)
            if (bands.at(id)->filament_id != band.filament_id) pitches[band.id] = 0.;
    }
    // Interior bands are constructed bottom-up. A solid roof or a shifted
    // strip cannot rely on a parallel open raster below it.
    for (auto it = plan.bands.rbegin(); it != plan.bands.rend(); ++it) {
        if (cancel) cancel();
        const TowerBand &upper = *it;
        if (upper.kind != TowerBandKind::Interior || upper.span.bottom_z <= EPSILON) continue;
        const auto demand = demands.find(upper.demand_id);
        const bool purge_here = demand != demands.end() && demand->second > 0.;
        const double pitch = pitches.try_emplace(upper.id, purge_here ? limits[upper.slot] : 0.).first->second;
        for (PlanId id : upper.supporting_bands) {
            const TowerBand &lower = *bands.at(id);
            if (lower.span.bottom_z <= EPSILON) continue;
            if (upper.supporting_bands.size() != 1 || lower.filament_id != upper.filament_id ||
                lower.interior_y_begin_mm != upper.interior_y_begin_mm || lower.interior_y_end_mm != upper.interior_y_end_mm ||
                lower.filled_y_end_mm != upper.filled_y_end_mm || pitch == 0.)
                pitches[id] = 0.;
            else
                pitches.try_emplace(id, pitch);
        }
    }
    return pitches;
}
} // namespace

ValidationResult generate_geometry(const TowerPlanningInput &input,
    MultiDiameterTowerPlan &plan, const std::function<void()> &cancel)
try {
    auto check_cancel = [&] { if (cancel) cancel(); };
    std::unordered_map<PlanId, double> demands;
    for (const auto &demand : input.demands) demands.emplace(demand.id, demand.required_volume);
    for (const auto &demand : input.auxiliary_demands) demands.emplace(demand.id, demand.required_volume);
    std::unordered_map<PlanId, const TowerBand *> bands;
    for (const auto &band : plan.bands) bands.emplace(band.id, &band);
    std::unordered_map<PlanId, TowerReservation *> reservations;
    for (auto &reservation : plan.reservations) reservations.emplace(reservation.demand_id, &reservation);
    if (auto failure = plan_structural_depths(input, plan, demands, cancel)) return failure;
    // A finer nozzle can place its turns beyond the two open ends of
    // wider rows. Turn those ends inward on the last supporting layer.
    std::unordered_map<PlanId, double> edge_supports;
    if (input.source_aligned_support)
        for (const TowerBand &upper : plan.bands) {
            check_cancel();
            if (upper.kind != TowerBandKind::Interior) continue;
            const double width = fill_slot(input, plan, upper).interior_width;
            for (PlanId id : upper.supporting_bands) {
                if (fill_slot(input, plan, *bands.at(id)).interior_width <= width) continue;
                auto [it, inserted] = edge_supports.emplace(id, width);
                if (!inserted) it->second = std::min(it->second, width);
            }
        }
    const auto pitches = aligned_pitches(input, plan, bands, demands, cancel);
    std::vector<WallOffsets> offsets(plan.slots.size());
    std::map<PlanId, Polyline> shaped_walls;
    if (auto failure = shaped_wall_outlines(input, plan, shaped_wall_layers(input, plan), shaped_walls, cancel))
        return failure;
    std::unordered_map<PlanId, double> purge_volumes;
    plan.footprint.clear();
    plan.maximum_z = 0.;
    for (const TowerBand &band : plan.bands)
        plan.maximum_z = std::max(plan.maximum_z, band.span.top_z);
    plan.purge.clear();
    size_t points_used = 0;
    const double edge_height = plan.shell_slot == invalid_index ? 0. : common_fill_height(plan);
    std::vector<SlotCoverage> slot_coverage(plan.slots.size());
    for (TowerBand &band : plan.bands) {
        check_cancel();
        band.paths.clear();
        band.area.clear();
        band.geometric_volume = band.effective_volume = band.purge_volume = 0.;
        band.brim_volume = band.brim_width = band.spaced_pitch_mm = 0.;
        const TowerMaterial *spec = material(input, band.filament_id);
        if (!spec || band.slot >= plan.slots.size())
            return error(PlanErrorCode::InvalidReference, "Tower band has no material or slot.",
                band.demand_id, band.filament_id, band.span.top_z);
        const TowerSlot slot = band.kind == TowerBandKind::OuterWall ?
            wall_slot(plan, band.slot) : fill_slot(input, plan, band);
        const double width = band.kind == TowerBandKind::OuterWall ? slot.wall_width : slot.interior_width;
        const Flow flow(float(width), float(band.span.height), float(spec->nozzle.diameter));
        if (!std::isfinite(flow.mm3_per_mm()) || flow.mm3_per_mm() <= 0. ||
            !std::isfinite(flow.spacing()) || flow.spacing() <= 0.)
            return error(PlanErrorCode::InvalidHeight, "Tower band cannot form a positive native Flow.",
                band.demand_id, band.filament_id, band.span.top_z);
        const auto demand = demands.find(band.demand_id);
        if (band.demand_id && demand == demands.end())
            return error(PlanErrorCode::InvalidReference, "Tower geometry references an unknown purge demand.", band.demand_id);
        const double required = band.demand_id ? demand->second : 0.;
        Polyline line;
        TowerPathKind remaining_kind = TowerPathKind::OuterWall;
        if (band.kind == TowerBandKind::OuterWall) {
            if (auto wall = shaped_walls.find(band.id); wall != shaped_walls.end()) {
                line = std::move(wall->second);
            } else {
                const double x0 = slot.minimum.x() + 0.5 * width;
                const double x1 = slot.maximum.x() - 0.5 * width;
                const double y0 = slot.minimum.y() + 0.5 * width;
                const double y1 = band.filled_y_end_mm < 0. ? slot.maximum.y() - 0.5 * width :
                    slot.minimum.y() + 1.5 * width + band.filled_y_end_mm;
                line.points = {placed(input.layout, x0, y0), placed(input.layout, x1, y0),
                               placed(input.layout, x1, y1), placed(input.layout, x0, y1),
                               placed(input.layout, x0, y0)};
            }
            if (points_used > input.layout.max_path_points ||
                line.points.size() > input.layout.max_path_points - points_used)
                return error(PlanErrorCode::InvalidBand, "Tower geometry exceeded its path-point budget.");
            points_used += line.points.size();
        } else {
            // Keep the end of each row above the same deposited edge when
            // layer height changes. The thinnest layer gives the widest pitch.
            // Row spacing and extrusion still follow this band's actual Flow.
            const double edge_inset = 0.5 * fill_edge_spacing(slot, edge_height);
            const double inset = slot.wall_width + edge_inset;
            const double x0 = slot.minimum.x() + inset;
            const double x1 = slot.maximum.x() - inset;
            const auto [begin, reserved_end] = interior_y_bounds(slot, band);
            const double end = band.filled_y_end_mm < 0. ? reserved_end :
                slot.minimum.y() + slot.wall_width + band.filled_y_end_mm;
            const double y0 = begin + edge_inset;
            const double y1 = end - edge_inset;
            if (!std::isfinite(begin) || !std::isfinite(end) || begin < slot.minimum.y() + slot.wall_width - EPSILON ||
                end > slot.maximum.y() - slot.wall_width + EPSILON)
                return error(PlanErrorCode::InvalidBand, "Tower segment leaves its slot interior.",
                    band.demand_id, band.filament_id, band.span.top_z);
            if (x1 - x0 <= EPSILON || y1 - y0 <= EPSILON)
                return order_error(x1 - x0 > EPSILON ? TowerOrderFailure::Capacity : TowerOrderFailure::None,
                    PlanErrorCode::InvalidBand, "Tower slot has insufficient interior capacity.",
                    band.demand_id, band.filament_id, band.span.top_z);
            const auto requested = pitches.find(band.id);
            // A thicker neighbour may limit the pitch, but never pack rows more
            // tightly than this layer's normal bonded fill.
            const double pitch = requested == pitches.end() ? flow.spacing() :
                std::max(double(flow.spacing()), requested->second);
            const auto edge = edge_supports.find(band.id);
            const bool turn_ends = edge != edge_supports.end();
            double row_intervals = std::ceil((y1 - y0) / pitch);
            if (turn_ends) {
                // The square join at a turn covers dx + dy <= width / sqrt(2).
                // The finer row is (width - upper_width) / 2 farther out.
                // Allow one closing row at this interface, never a dense
                // repack of the strip. Actual deposition is checked below.
                const double max_pitch = edge->second + (std::sqrt(2.) - 1.) * width;
                const double needed = std::ceil((y1 - y0) / max_pitch);
                if (needed == row_intervals + 1.) row_intervals = needed;
            }
            if (!std::isfinite(row_intervals) || points_used > input.layout.max_path_points ||
                row_intervals + 1. + turn_ends > double((input.layout.max_path_points - points_used) / 2))
                return error(PlanErrorCode::InvalidBand, "Tower geometry exceeded its path-point budget.");
            const size_t intervals = std::max(size_t(1), size_t(row_intervals));
            const size_t rows = intervals + 1;
            points_used += 2 * (rows + turn_ends);
            line.points.reserve(2 * (rows + turn_ends));
            const double actual_pitch = (y1 - y0) / double(intervals);
            if (pitch > flow.spacing() && actual_pitch > flow.spacing()) band.spaced_pitch_mm = actual_pitch;
            if (turn_ends) line.points.push_back(placed(input.layout, x0, y0 + 0.5 * actual_pitch));
            for (size_t row = 0; row < rows; ++row) {
                if ((row & 255) == 0) check_cancel();
                const double y = y0 + (y1 - y0) * double(row) / double(intervals);
                line.points.push_back(placed(input.layout, row % 2 == 0 ? x0 : x1, y));
                line.points.push_back(placed(input.layout, row % 2 == 0 ? x1 : x0, y));
            }
            if (turn_ends) line.points.push_back(placed(input.layout, intervals % 2 == 0 ? x1 : x0, y1 - 0.5 * actual_pitch));
            if (band.id % 2 == 0) line.reverse();
            bool contact = false;
            for (PlanId supporting : band.supporting_bands) {
                const auto found = bands.find(supporting);
                if (found != bands.end() && found->second->filament_id != band.filament_id) {
                    const auto [lower_begin, lower_reserved] = interior_y_bounds(slot, *found->second);
                    const double lower_end = found->second->filled_y_end_mm < 0. ? lower_reserved :
                        slot.minimum.y() + slot.wall_width + found->second->filled_y_end_mm;
                    if (std::min(end, lower_end) > std::max(begin, lower_begin) + SCALING_FACTOR)
                        contact = true;
                }
            }
            const auto reservation = reservations.find(band.demand_id);
            if (reservation != reservations.end())
                reservation->second->area = interior_rectangle(input.layout, slot, band);
            remaining_kind = contact ? TowerPathKind::MaterialContact :
                (required > 0. ? TowerPathKind::FinishFill : TowerPathKind::SupportFill);
        }
        if (required == 0.) {
            add_path(band, remaining_kind, std::move(line), flow, spec->extrusion_multiplier);
        } else {
            const double effective_per_mm = flow.mm3_per_mm() * spec->extrusion_multiplier;
            const double available = unscale<double>(line.length()) * effective_per_mm;
            if (available + 1e-8 < required)
                return order_error(TowerOrderFailure::Capacity,
                    PlanErrorCode::InvalidBand, "Tower slot has insufficient purge capacity.",
                    band.demand_id, band.filament_id, band.span.top_z);
            // Explicit residency feedback may consume a structural band's
            // prefix. Its geometry, material and Z remain unchanged; only this
            // assigned prefix gains purge credit. Wall pieces join back into
            // the original closed ring after splitting.
            const size_t original_points = line.points.size();
            const double cut = purge_cut(required, effective_per_mm);
            if (cut >= line.length()) {
                add_path(band, TowerPathKind::Purge, std::move(line), flow, spec->extrusion_multiplier);
            } else {
                Polyline purge, finish;
                if (!line.split_at_length(cut, &purge, &finish))
                    return error(PlanErrorCode::MissingPath, "Tower purge path could not be split at its volume budget.", band.demand_id);
                add_path(band, TowerPathKind::Purge, std::move(purge), flow, spec->extrusion_multiplier);
                add_path(band, remaining_kind, std::move(finish), flow, spec->extrusion_multiplier);
                size_t retained = 0;
                for (const auto &path : band.paths) retained += path.path.polyline.points.size();
                if (retained > original_points) {
                    const size_t extra = retained - original_points;
                    if (extra > input.layout.max_path_points - points_used)
                        return error(PlanErrorCode::InvalidBand, "Tower geometry exceeded its path-point budget.");
                    points_used += extra;
                }
            }
            if (band.purge_volume + 1e-8 < required)
                return order_error(TowerOrderFailure::Capacity,
                    PlanErrorCode::InvalidBand, "Rounded tower path has insufficient purge capacity.",
                    band.demand_id, band.filament_id, band.span.top_z);
        }
        // Adhesion and taper follow the complete wall, outside its purge prefix.
        const bool bed = band.span.bottom_z <= EPSILON;
        if (band.kind == TowerBandKind::OuterWall && input.layout.brim_width != 0. && (bed || input.layout.chamfer)) {
            auto &wall = offsets[band.slot];
            if (auto failure = wall_offsets(input.layout, plan, band, wall)) return failure;
            if (bed) band.brim_width = wall.brim.width();
            for (const Polyline &path : wall.paths) {
                check_cancel();
                if (path.size() > input.layout.max_path_points - points_used)
                    return error(PlanErrorCode::InvalidBand, "Tower brim exceeds the path-point budget.", band.id);
                points_used += path.size();
                add_path(band, bed ? TowerPathKind::Brim : TowerPathKind::Chamfer, path, flow, spec->extrusion_multiplier);
            }
        }
        band.area = slot_coverage[band.slot].sweep(band);
        if (band.area.empty() || band.paths.empty())
            return error(PlanErrorCode::MissingPath, "Tower band generated no deposited geometry.",
                band.demand_id, band.filament_id, band.span.top_z);
        // Keep the union bounded by a column outline instead of accumulating
        // identical footprints from every layer in one very large boolean.
        slot_coverage[band.slot].add(band);
        if (band.demand_id != 0) purge_volumes[band.demand_id] += band.purge_volume;
    }
    check_cancel();
    plan.footprint = combined_coverage(slot_coverage);
    for (const TowerPurgeDemand &demand : input.demands) {
        check_cancel();
        plan.purge.push_back({demand.id, demand.transaction_id, demand.required_volume, purge_volumes[demand.id]});
    }
    for (const TowerAuxiliaryPurgeDemand &demand : input.auxiliary_demands) {
        check_cancel();
        plan.purge.push_back({demand.id, demand.transaction_id, demand.required_volume, purge_volumes[demand.id]});
    }
    return {};
} catch (const FlowError &exception) {
    return error(PlanErrorCode::InvalidHeight, std::string("Tower Flow failed: ") + exception.what());
}

namespace {

// Keep native rows where the grid meets an existing landing. UpperTurns
// protects turns near the grid entry, bounded by one qualified bridge span.
enum class LandingRows { None, Last, First, Both, UpperTurns };

// Fill the structural tail with ribs that carry the next printed band.
const char *structural_lattice(const TowerPlanningInput &input, const TowerBand &band, const TowerSlot &slot,
    const std::vector<TowerBand *> &above, double limit, double edge_height, size_t available_points,
    bool split_purge, LandingRows landing, Polyline &result, const std::function<void()> &cancel, size_t purge_rows = 0)
{
    const auto &tail = band.paths.back().path;
    const Points &points = purge_rows ? band.paths.front().path.polyline.points : tail.polyline.points;
    const double angle = input.layout.rotation_degrees * M_PI / 180.;
    const Vec2d x_axis(std::cos(angle), std::sin(angle)), y_axis(-x_axis.y(), x_axis.x());
    const auto local = [&](const Point &point) {
        const Vec2d p(unscale<double>(point.x()) - input.layout.origin.x(), unscale<double>(point.y()) - input.layout.origin.y());
        return Vec2d(p.dot(x_axis), p.dot(y_axis));
    };
    const double inset = slot.wall_width + 0.5 * fill_edge_spacing(slot, edge_height);
    // After XY quantization, a rotated rib right at the wall can miss
    // half a bead of landing by one output step. Budget one step for each
    // layer and keep a full transverse row under the next purge entry.
    const bool rotated_grid = purge_rows && std::abs(std::remainder(input.layout.rotation_degrees, 90.)) > EPSILON;
    const double margin = rotated_grid ? 2. * GCodeFormatter::XYZ_EPSILON : 0.;
    const double left = slot.minimum.x() + inset + margin, right = slot.maximum.x() - inset - margin;
    // Each native purge row consists of an entry and an exit. Keep the
    // connector into the next row even when the purge ended inside that row.
    size_t start = 2 * purge_rows;
    if (!purge_rows) {
        for (; start + 1 < points.size(); ++start) {
            const Vec2d a = local(points[start]), b = local(points[start + 1]);
            if (std::abs(std::min(a.x(), b.x()) - left) < EPSILON &&
                std::abs(std::max(a.x(), b.x()) - right) < EPSILON && std::abs(a.y() - b.y()) < EPSILON) break;
        }
    }
    if (start + 1 >= points.size()) return "no_complete_structural_rows";
    const double first_y = local(points[start]).y(), y1 = local(tail.polyline.points.back()).y();
    const double direction = y1 > first_y ? 1. : -1.;
    const bool keep_last_row = rotated_grid || landing == LandingRows::Last || landing == LandingRows::Both;
    double leading_depth = 0.;
    std::vector<Vec2d> turns;
    Points scratch;
    for (const TowerBand *upper : above) {
        if (cancel) cancel();
        for (const TowerPath &part : upper->paths) {
            const Points &upper_points = support_points(part, input.layout, split_purge, scratch);
            for (size_t i = 0; i < upper_points.size(); ++i) {
                if ((i % 512) == 0 && cancel) cancel();
                Vec2d p = local(upper_points[i]);
                if (p.x() <= left + tail.width || p.x() >= right - tail.width) continue;
                const double depth = direction * (p.y() - first_y);
                if (depth < -tail.width || depth > std::abs(y1 - first_y) + tail.width) continue;
                if (landing == LandingRows::UpperTurns && depth <= limit)
                    leading_depth = std::max(leading_depth, depth);
                // A terminal stroke has only one side to land on. Put the rib
                // slightly under that side. Shared turns retain their exact X.
                if (rotated_grid && upper->paths.size() == 1 && i > 0 && i + 1 == upper_points.size()) {
                    const Vec2d prev = local(upper_points[i - 1]);
                    if (std::abs(prev.y() - p.y()) < EPSILON)
                        p.x() += prev.x() < p.x() ? -margin : margin;
                }
                turns.push_back(p);
            }
        }
    }
    if (landing == LandingRows::First || landing == LandingRows::Both || landing == LandingRows::UpperTurns) {
        // Advance by full rows only, keeping the connecting turn and the
        // original purge endpoint. Never start a rib inside a partial row.
        size_t next = start + 2;
        while (next + 1 < points.size() && direction * (local(points[next]).y() - first_y) < leading_depth)
            next += 2;
        if (next + 1 >= points.size() || (landing == LandingRows::UpperTurns && next == start + 2))
            return "no_complete_structural_rows";
        start = next;
    }
    const Vec2d entry = local(points[start]);
    const double y0 = entry.y();
    if (direction * (y1 - y0) < tail.width * 0.5) return "no_complete_structural_rows";
    std::vector<double> targets{left, right};
    for (const auto &p : turns)
        if (direction * (p.y() - y0) >= -tail.width) targets.push_back(p.x());
    std::sort(targets.begin(), targets.end());
    if (limit < tail.width) return "span_below_line_width";
    std::vector<double> ribs{left};
    for (const double target : targets) {
        const double begin = ribs.back(), width = target - begin;
        if (width < tail.width - EPSILON) continue;
        // Below this pitch two ribs consume the same track. Keep its original dense fill.
        const double intervals = std::max(1., std::ceil(width / limit));
        if (intervals >= double(available_points) || ribs.size() + size_t(intervals) > available_points / 2)
            return "path_point_budget";
        for (size_t i = 1; i <= size_t(intervals); ++i)
            ribs.push_back(i == size_t(intervals) ? target : begin + width * double(i) / intervals);
    }
    if (ribs.back() != right) return "no_side_wall_attachment";
    // A neighbouring strip can land just beyond a rib's flat end. In the
    // fallback keep the last native row across the entire strip. Retain all
    // upper targets, including those which cross the row from outside it.
    double far_y = y1;
    if (keep_last_row) {
        const Points &end_rows = tail.polyline.points;
        if (end_rows.size() < 4 || (!purge_rows && start + 3 >= end_rows.size()) ||
            std::abs(local(end_rows[end_rows.size() - 2]).y() - y1) > EPSILON)
            return "no_complete_structural_rows";
        far_y = local(end_rows[end_rows.size() - 3]).y();
        if (std::abs(far_y - y0) < tail.width * 0.5 || std::abs(y1 - far_y) < tail.width * 0.5)
            return "no_complete_structural_rows";
        // End the continuous zigzag on the retained side without retracing a rib.
        if (ribs.size() % 2 == 0) {
            size_t gap = 1;
            for (size_t i = 2; i < ribs.size(); ++i)
                if (ribs[i] - ribs[i-1] > ribs[gap] - ribs[gap-1]) gap = i;
            if (ribs[gap] - ribs[gap-1] < 2. * tail.width) return "no_room_for_landing_row";
            ribs.insert(ribs.begin() + gap, 0.5 * (ribs[gap] + ribs[gap-1]));
        }
    }
    if (entry.x() > 0.5 * (left + right)) std::reverse(ribs.begin(), ribs.end());
    if (start + 2 * ribs.size() + (keep_last_row ? 2 : 0) > available_points) return "path_point_budget";
    result.points.assign(points.begin(), points.begin() + start + 1);
    for (size_t i = 0; i < ribs.size(); ++i) {
        if ((i % 128) == 0 && cancel) cancel();
        if (i) result.points.push_back(placed(input.layout, ribs[i], i % 2 ? far_y : y0));
        result.points.push_back(placed(input.layout, ribs[i], i % 2 ? y0 : far_y));
    }
    if (keep_last_row) {
        result.points.push_back(placed(input.layout, ribs.back(), y1));
        // Finish at the original wall even when the ribs were inset.
        const double end_x = ribs.front() + (ribs.front() < ribs.back() ? -margin : margin);
        result.points.push_back(placed(input.layout, end_x, y1));
    }
    if (!purge_rows && result.length() + scale_(tail.width) >= tail.polyline.length()) return "dense_path_shorter";
    return nullptr;
}

// Keep the entry and at least one full raster row. The last rows of a long
// purge can then follow the supporting ribs instead of adding a second fill
// on top of a completed purge. Split the continuous path at the same budget.
std::vector<TowerPath> purge_grid_paths(const TowerPlanningInput &input, const TowerBand &band,
    const TowerSlot &slot, const std::vector<TowerBand *> &above, double limit, double edge_height,
    size_t available, size_t rows, double multiplier, double required, const std::function<void()> &cancel)
{
    Polyline grid, purge, finish;
    if (structural_lattice(input, band, slot, above, limit, edge_height, available, true,
                           LandingRows::None, grid, cancel, rows)) return {};
    const double rate = band.paths.front().path.mm3_per_mm * multiplier;
    const double cut = purge_cut(required, rate);
    if (grid.length() < cut + scale_(0.01) || !grid.split_at_length(cut, &purge, &finish)) return {};
    const double actual = unscale<double>(purge.length()) * rate;
    if (actual + 1.e-8 < required || std::abs(actual - band.purge_volume) >= 0.0001) return {};
    auto paths = band.paths;
    paths.front().path.polyline = std::move(purge);
    paths.back().path.polyline = std::move(finish);
    return paths;
}

void update_band_coverage(TowerBand &band, double multiplier)
{
    Polygons coverage;
    band.geometric_volume = band.purge_volume = 0.;
    for (const TowerPath &part : band.paths) {
        const double volume = part.path.total_volume();
        band.geometric_volume += volume;
        if (part.kind == TowerPathKind::Purge) band.purge_volume += volume * multiplier;
        part.path.polygons_covered_by_width(coverage, 0.f);
    }
    band.area = union_ex(coverage);
    band.effective_volume = band.geometric_volume * multiplier;
}

// A dense purge can be refitted without changing its neighbours. Keep the
// tail's purpose, make both halves use the actual Flow and recheck both faces.
bool refit_dense_purge(const TowerPlanningInput &input, TowerSlot slot, const TowerMaterial &spec,
    TowerBand &band, double required, double edge_height, const FittedRows &fit, bool alternate,
    const std::function<void()> &cancel)
{
    if (band.paths.size() != 2 || band.paths.front().kind != TowerPathKind::Purge ||
        (band.paths.back().kind != TowerPathKind::FinishFill && band.paths.back().kind != TowerPathKind::MaterialContact))
        return false;
    slot.interior_width = fit.width;
    const double edge = 0.5 * fill_edge_spacing(slot, edge_height);
    const auto [begin, end] = interior_y_bounds(slot, band);
    const double x0 = slot.minimum.x() + slot.wall_width + edge;
    const double x1 = slot.maximum.x() - slot.wall_width - edge;
    if (x1 - x0 <= EPSILON || end - begin - 2. * edge <= EPSILON) return false;
    const Flow flow(float(fit.width), float(band.span.height), float(slot.nozzle_diameter));
    const double per_mm = flow.mm3_per_mm() * spec.extrusion_multiplier;
    const double cut = purge_cut(required, per_mm);
    // A wider open meander leaves the narrower layer above overhanging
    // at the flat ends. Put two rows and the turns into a closed outline.
    const double y0 = begin + edge, y1 = end - edge;
    const double pitch = (y1 - y0) / double(fit.count - 1);
    // At half pitch the circular turn reaches sqrt(r^2 - (pitch/2)^2)
    // toward the straight side. Reserve two 0.001 mm output steps at the join.
    const double inset = 0.5 * (fit.width + std::sqrt(std::max(0., fit.width * fit.width - pitch * pitch))) - 0.002;
    if (x1 - x0 <= 2. * inset + EPSILON) return false;
    Polyline line;
    line.points.reserve(2 * fit.count + 3);
    const auto append = [&](double x, double y) {
        if ((band.id % 2 == 0) != alternate) {
            x = x1 - (x - x0);
            y = y1 - (y - y0);
        }
        line.points.push_back(placed(input.layout, x, y));
    };
    append(x0 + inset, y0);
    append(x1, y0);
    append(x1, y1);
    append(x0, y1);
    append(x0, y0);
    append(x0 + inset, y0);
    const size_t inner = fit.count - 2;
    for (size_t i = 0; i < inner; ++i) {
        if ((i & 255) == 0 && cancel) cancel();
        const double y = y0 + pitch * double(i + 1);
        append(i % 2 == 0 ? x0 + inset : x1 - inset, y);
        append(i % 2 == 0 ? x1 - inset : x0 + inset, y);
    }
    append(inner % 2 == 0 ? x0 + inset : x1 - inset, y1 - 1.5 * pitch);
    Polyline purge, finish;
    if (cut >= line.length() || unscale<double>(line.length()) * per_mm >= band.effective_volume ||
        !line.split_at_length(cut, &purge, &finish) || finish.length() < scale_(0.01)) return false;
    const double actual = unscale<double>(purge.length()) * per_mm;
    if (actual + 1e-8 < required || std::abs(actual - band.purge_volume) >= 0.0001) return false;
    const auto tail = band.paths.back().kind;
    band.paths.clear();
    band.geometric_volume = band.effective_volume = band.purge_volume = 0.;
    add_path(band, TowerPathKind::Purge, std::move(purge), flow, spec.extrusion_multiplier);
    add_path(band, tail, std::move(finish), flow, spec.extrusion_multiplier);
    return true;
}

enum class FillPass { Structure, Contacts, Width };

bool refine_tower_bands(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel, FillPass pass)
{
    const bool contacts_only = pass == FillPass::Contacts;
    const bool fit_width = pass == FillPass::Width;
    if (!input.compact_structure || !std::isfinite(input.bridge_limit_mm) ||
        (!input.use_purge_as_support && (!(input.bridge_limit_mm > 0.) ||
            std::none_of(input.materials.begin(), input.materials.end(), [](const TowerMaterial &m) {
                return m.auto_sparse_support || (std::isfinite(m.qualified_bridge_span_mm) && m.qualified_bridge_span_mm > 0.);
            })))) return false;
    std::unordered_map<PlanId, TowerBand *> bands;
    std::unordered_map<PlanId, std::vector<TowerBand *>> children;
    size_t points_used = 0;
    for (TowerBand &band : plan.bands) {
        if (band.sparse_structure && pass == FillPass::Structure) return false; // Optimize a settled plan only once.
        bands.emplace(band.id, &band);
        for (PlanId support : band.supporting_bands) children[support].push_back(&band);
        if (!fit_width)
            for (const TowerPath &part : band.paths) points_used += part.path.polyline.points.size();
    }
    std::unordered_map<PlanId, TowerPurgeLedger *> demands;
    if (fit_width || plan.purge_grid)
        for (auto &entry : plan.purge) demands.emplace(entry.demand_id, &entry);
    const auto contacts = contacts_only ? contact_bands(input, bands) : std::unordered_set<PlanId>{};
    if (contacts_only && contacts.empty()) return false;
    std::unordered_map<PlanId, BridgeBearings> rounded_bearings;
    const auto walls = fit_width ? ShellWallLayers{} : shaped_wall_layers(input, plan);
    const auto check_lower = [&](const TowerBand &upper, double &longest) -> const char * {
        std::vector<const BridgeBearings *> bearings;
        bool continuous_contact = false, open_lower = false;
        for (PlanId id : upper.supporting_bands) {
            const TowerBand &lower = *bands.at(id);
            continuous_contact |= pass != FillPass::Structure ? requires_solid_contact(input, lower, upper) :
                                                  lower.filament_id != upper.filament_id;
            open_lower |= lower.sparse_structure || lower.spaced_pitch_mm > 0.;
            auto found = rounded_bearings.try_emplace(id);
            if (found.second) found.first->second = rounded_bridge_bearings(lower, cancel,
                (fit_width || plan.purge_grid) ? &input.layout : nullptr);
            bearings.push_back(&found.first->second);
        }
        if (fit_width && continuous_contact) return "protected_material_contact";
        return check_emitted_bridge_support(input, upper, bearings, continuous_contact || !open_lower, longest, cancel,
            plan.purge_grid || pass != FillPass::Structure);
    };

    const auto check_interfaces = [&](TowerBand &band, const std::vector<TowerBand *> &above) -> const char * {
        rounded_bearings.erase(band.id);
        double own_span = 0.;
        const char *reason = check_lower(band, own_span);
        std::vector<double> above_spans;
        for (TowerBand *upper : above) {
            if (reason) break;
            double longest = 0.;
            reason = check_lower(*upper, longest);
            above_spans.push_back(longest);
        }
        if (reason) return reason;
        for (size_t i = 0; i < above.size(); ++i) above[i]->max_unsupported_mm = above_spans[i];
        band.max_unsupported_mm = own_span;
        return nullptr;
    };
    const double edge_height = plan.shell_slot == invalid_index ? 0. : common_fill_height(plan);
    bool changed = false;
    for (auto it = plan.schedule.rbegin(); it != plan.schedule.rend(); ++it) {
        if (cancel) cancel();
        if (!it->band_id) continue;
        TowerBand &band = *bands.at(it->band_id);
        if (fit_width) {
            if (band.kind != TowerBandKind::Interior || band.sparse_structure || band.span.bottom_z <= EPSILON) continue;
            const auto demand = demands.find(band.demand_id);
            if (demand == demands.end() || demand->second->actual_volume != band.purge_volume) continue;
            const auto &spec = *material(input, band.filament_id);
            const auto slot = fill_slot(input, plan, band);
            const auto fit = fitted_purge_rows(input, slot, band, spec, edge_height);
            if (!fit) continue;
            // Start on the same side as the original strip. The opposite
            // outline may land on a rib when the usual entry is unsupported.
            for (bool alternate : {false, true}) {
                TowerBand trial = band;
                if (!refit_dense_purge(input, slot, spec, trial, demand->second->required_volume, edge_height, *fit, alternate, cancel))
                    break;
                update_band_coverage(trial, spec.extrusion_multiplier);
                if (trial.effective_volume >= band.effective_volume) break;
                std::swap(band, trial);
                if (check_interfaces(band, children[band.id])) {
                    band = std::move(trial);
                    rounded_bearings.erase(band.id);
                    continue;
                }
                demand->second->actual_volume = band.purge_volume;
                band.structure_reason = "fitted_purge_rows";
                changed = true;
                break;
            }
            continue;
        }
        if (contacts_only && (band.sparse_structure || !contacts.count(band.id))) continue;
        if (band.kind != TowerBandKind::Interior) { band.structure_reason = "closed_wall"; continue; }
        if (band.span.bottom_z <= EPSILON) { band.structure_reason = "bed_foundation"; continue; }
        const TowerMaterial &spec = *material(input, band.filament_id);
        if (!input.use_purge_as_support && !spec.auto_sparse_support && plan.shell_slot != invalid_index && input.shell_adhesion_category >= 0 &&
            plan.slots[band.slot].adhesion_category != input.shell_adhesion_category) {
            // This partition must carry its next layer without bonding to the shared wall.
            band.structure_reason = "independent_dense_partition";
            continue;
        }
        const TowerPathKind kind = band.paths.back().kind;
        if (!can_thin_fill(input, kind, band.purge_volume > 0.)) {
            band.structure_reason = "protected_path";
            continue;
        }
        if (kind == TowerPathKind::MaterialContact && (!contacts_only ||
            std::any_of(band.supporting_bands.begin(), band.supporting_bands.end(),
                [&](PlanId id) { return requires_solid_contact(input, *bands.at(id), band); }))) {
            band.structure_reason = "material_contact";
            continue;
        }
        const auto &above = children[band.id];
        if (std::any_of(above.begin(), above.end(), [&](const TowerBand *child) {
                return contacts_only ? requires_solid_contact(input, band, *child) : child->filament_id != band.filament_id;
            })) {
            band.structure_reason = "material_contact_above";
            continue;
        }
        double height = band.span.height;
        // Supporting bands are linked by actual deposition in this slot, even across other nozzles' layers.
        if (spec.auto_sparse_support)
            for (const TowerBand *upper : above) height = std::min(height, upper->span.height);
        const double limit = tower_bridge_limit(input, spec, height);
        if (limit <= 0. && !input.use_purge_as_support) { band.structure_reason = "unqualified_material"; continue; }
        size_t original_points = 0;
        for (const TowerPath &part : band.paths) original_points += part.path.polyline.points.size();
        const size_t available = input.layout.max_path_points - (points_used - original_points);
        const TowerSlot slot = fill_slot(input, plan, band);
        struct Candidate {
            std::vector<TowerPath> paths;
            bool partial = false;
            bool purge_grid = false;
            double length = 0.;
        };
        std::vector<Candidate> candidates;
        const auto offer = [&](std::vector<TowerPath> paths, bool partial, bool purge_grid = false) {
            size_t points = 0;
            double length = 0.;
            for (const TowerPath &part : paths) {
                points += part.path.polyline.points.size();
                length += part.path.length();
            }
            const double original = scale_(band.geometric_volume / band.paths.front().path.mm3_per_mm);
            if (points <= available && length > 0. && length + scale_(slot.interior_width) < original)
                candidates.push_back({std::move(paths), partial, purge_grid, length});
        };
        // Framework keeps a full-depth lattice (or the original raster if unqualified).
        const bool allow_partial = input.use_purge_as_support && !input.layout.framework;
        if (allow_partial) {
            if (band.purge_volume > 0.) {
                offer({band.paths.front()}, true);
            } else if (above.empty()) {
                // Terminal zero-volume source reservations still require a real
                // visit. One supported cross-tie joins the walls without a grid.
                TowerPath tie = band.paths.front();
                const Points &rows = band.paths.front().path.polyline.points;
                const size_t mid = 2 * (rows.size() / 4);
                // Flat caps on a lone transverse row stop inside the long walls.
                // Keep its two adjacent native turns so the bead sides join both walls.
                if (mid > 0 && mid + 2 < rows.size())
                    tie.path.polyline.points.assign(rows.begin() + mid - 1, rows.begin() + mid + 3);
                offer({std::move(tie)}, true);
            }
        }
        if (plan.purge_grid && pass == FillPass::Structure && allow_partial && limit > 0. &&
            !above.empty() && kind == TowerPathKind::FinishFill && band.paths.size() == 2 &&
            band.spaced_pitch_mm == 0.) {
            const auto demand = demands.find(band.demand_id);
            if (demand != demands.end() && demand->second->actual_volume == band.purge_volume) {
                // A grid already crosses the width once. Try starting one or two
                // rows earlier; never enumerate every cut on a large purge.
                const size_t rows = band.paths.front().path.polyline.points.size() / 2;
                for (size_t shift = 1; shift <= 2 && shift < rows; ++shift) {
                    auto paths = purge_grid_paths(input, band, slot, above, limit, edge_height, available,
                        rows - shift, spec.extrusion_multiplier, demand->second->required_volume, cancel);
                    if (!paths.empty()) offer(std::move(paths), false, true);
                }
            }
        }
        const char *reason = "no_structural_saving";
        if (limit > 0. && !(allow_partial && above.empty())) {
            for (auto landing : {LandingRows::None, LandingRows::Last, LandingRows::First,
                                 LandingRows::Both, LandingRows::UpperTurns}) {
                if (landing != LandingRows::None && (!contacts_only || above.empty())) break;
                Polyline lattice;
                reason = structural_lattice(input, band, slot, above, limit, edge_height, available,
                                            contacts_only, landing, lattice, cancel);
                if (!reason) {
                    auto paths = band.paths;
                    paths.back().path.polyline = std::move(lattice);
                    offer(std::move(paths), false);
                }
            }
        }
        // An existing purge can carry the next band. Keep the grid if the
        // shorter option cannot support the actual deposition above.
        std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
            return a.length < b.length;
        });
        for (Candidate &choice : candidates) {
            TowerBand original = band;
            band.paths = std::move(choice.paths);
            update_band_coverage(band, spec.extrusion_multiplier);
            band.sparse_structure = true;
            if (band.purge_volume == 0.) band.spaced_pitch_mm = 0.; // Lattice replaces the entire raster.
            band.support_driven = choice.partial;
            const bool terminal_tie = above.empty() && band.purge_volume == 0.;
            reason = choice.partial && !terminal_tie ? nullptr : check_sparse_footprint(input, slot, band, limit, edge_height, &walls);
            if (!reason) reason = check_interfaces(band, above);
            if (reason) {
                band = std::move(original);
                rounded_bearings.erase(band.id);
                continue;
            }
            if (choice.purge_grid) {
                demands.at(band.demand_id)->actual_volume = band.purge_volume;
                band.structure_reason = "purge_grid";
            } else {
                band.structure_reason = choice.partial && above.empty() ? (band.purge_volume > 0. ? "terminal_purge" : "terminal_tie") :
                    (limit <= 0. ? "self_supported_tracks" :
                        (choice.partial && band.purge_volume > 0. ? "purge_support_tracks" : "support_grid"));
            }
            points_used -= original_points;
            for (const TowerPath &part : band.paths) points_used += part.path.polyline.points.size();
            changed = true;
            break;
        }
        if (!band.sparse_structure) band.structure_reason = reason ? reason : "no_structural_saving";
    }
    return changed;
}

bool apply_tower_fill(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel, FillPass pass, SignatureMode mode)
{
    if (!refine_tower_bands(input, plan, cancel, pass)) return false;
    std::vector<SlotCoverage> by_slot(plan.slots.size());
    for (const TowerBand &band : plan.bands) {
        if (cancel) cancel();
        by_slot[band.slot].add(band);
    }
    plan.footprint = combined_coverage(by_slot);
    if (mode == SignatureMode::DeferToBinding)
        plan.signature.clear();
    else
        plan.signature = signature(input, plan);
    return true;
}
} // namespace

bool apply_sparse_tower_structure(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel, SignatureMode mode)
{
    return apply_tower_fill(input, plan, cancel, FillPass::Structure, mode);
}

std::optional<MultiDiameterTowerPlan> purge_grid_candidate(const TowerPlanningInput &input,
    const MultiDiameterTowerPlan &selected, const std::function<void()> &cancel, SignatureMode mode)
{
    if (selected.purge_grid || selected.shell_slot == invalid_index || !input.compact_structure ||
        !input.use_purge_as_support || !input.sparse_finish_fill || input.source_aligned_support ||
        !input.fixed_shell || !input.common_shell || input.per_layer_shell || input.wall_filament != invalid_tool ||
        input.layout.framework || input.layout.purge.flow != 1. || input.layout.purge.spacing != 1.) return std::nullopt;

    const auto eligible = [&](const TowerBand &band) {
        if (band.kind != TowerBandKind::Interior || band.span.bottom_z <= EPSILON ||
            band.paths.size() != 2 || band.paths.front().kind != TowerPathKind::Purge ||
            band.paths.back().kind != TowerPathKind::FinishFill || band.spaced_pitch_mm != 0. ||
            band.paths.front().path.polyline.points.size() < 4) return false;
        const auto *spec = material(input, band.filament_id);
        return spec && tower_bridge_limit(input, *spec, band.span.height) >= band.paths.front().path.width;
    };
    if (std::none_of(selected.bands.begin(), selected.bands.end(), eligible)) return std::nullopt;

    // The old lattice only supports the old turns. Start from the native rows
    // so each lower grid can support the actual new turns selected above it.
    // Slot allocation, layer boundaries, visits and purge reservations stay fixed.
    auto trial = selected;
    trial.purge_grid = true;
    for (auto &band : trial.bands) {
        band.sparse_structure = band.support_driven = false;
        band.max_unsupported_mm = 0.;
        band.structure_reason = "dense";
    }
    if (generate_geometry(input, trial, cancel) || !apply_sparse_tower_structure(input, trial, cancel, mode))
        return std::nullopt;
    // A shorter grid can force more infill below it. Check the whole
    // structure before rebinding the (often much larger) source schedule.
    double saved = 0.;
    bool used = false;
    for (size_t i = 0; i < trial.bands.size(); ++i) {
        const auto &old = selected.bands[i], &band = trial.bands[i];
        saved += (old.effective_volume - old.purge_volume) - (band.effective_volume - band.purge_volume);
        used |= std::string_view(band.structure_reason) == "purge_grid";
    }
    if (!used || !(saved > 0.)) return std::nullopt;
    return trial;
}

bool thin_material_contacts(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel, SignatureMode mode)
{
    return apply_tower_fill(input, plan, cancel, FillPass::Contacts, mode);
}

bool fit_dense_purge_widths(const TowerPlanningInput &input, MultiDiameterTowerPlan &plan,
    const std::function<void()> &cancel, SignatureMode mode)
{
    return apply_tower_fill(input, plan, cancel, FillPass::Width, mode);
}

} // namespace Slic3r::MultiDiameter::TowerPlanning
