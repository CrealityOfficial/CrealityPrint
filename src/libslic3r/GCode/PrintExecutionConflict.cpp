#include "PrintExecutionConflict.hpp"
#include "PrintExecutionInput.hpp"
#include "../AABBTreeIndirect.hpp"
#include "../MultiDiameterModel.hpp"
#include "../MultiDiameterPathClearance.hpp"
#include "../Print.hpp"

#include <boost/log/trivial.hpp>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>

namespace Slic3r::MultiDiameter {
namespace {

using Box = Eigen::AlignedBox3d;

struct PlacedPath {
    const ExtrusionPath *path;
    Box bounds; // Includes half the native path width and the actual deposition Z interval.
    double spacing;
};

struct Instance {
    size_t object_id;
    const PrintObject *object;
    size_t index;
    Point shift;
    Box bounds;
    std::vector<PlacedPath> paths;
};

Box deposited_box(const Point &lo, const Point &hi, double radius, double bottom, double top)
{
    return {Vec3d(unscale<double>(lo.x()) - radius, unscale<double>(lo.y()) - radius, bottom),
            Vec3d(unscale<double>(hi.x()) + radius, unscale<double>(hi.y()) + radius, top)};
}

bool append_paths(Instance &instance, const std::vector<const ExtrusionPath *> &paths, const ZSpan &span,
                  DepositionCrossSection section, double actual_height)
{
    const double bottom = deposited_bottom_z(span, section, actual_height);
    for (const ExtrusionPath *path : paths) {
        if (path->is_force_no_extrusion()) continue;
        if (path->polyline.points.size() < 2 || path->has_path3() || !path->polyline.fitting_result.empty())
            return false;
        const BoundingBox xy = path->polyline.bounding_box();
        const Box bounds = deposited_box(xy.min + instance.shift, xy.max + instance.shift, 0.5 * path->width,
            bottom, span.top_z);
        instance.bounds.extend(bounds);
        const double spacing = deposited_line_spacing(path->width, path->height, section);
        instance.paths.push_back({path, bounds, spacing});
    }
    return true;
}

struct Segment {
    Line line;
    const PlacedPath *source;
};

// Keep the spatial index local to the volume shared by the two instance boxes.
template<class Fn>
void visit_segments(const Instance &instance, const Box &shared, const std::function<void()> &cancel, Fn visit)
{
    for (const PlacedPath &source : instance.paths) {
        if (cancel) cancel();
        if (!source.bounds.intersects(shared)) continue;
        const Points &points = source.path->polyline.points;
        for (size_t i = 1; i < points.size(); ++i) {
            if ((i % 1024) == 0 && cancel) cancel();
            if (points[i] == points[i - 1]) continue;
            const Line line(points[i - 1] + instance.shift, points[i] + instance.shift);
            const Box bounds = deposited_box(line.a.cwiseMin(line.b), line.a.cwiseMax(line.b),
                0.5 * source.path->width, source.bounds.min().z(), source.bounds.max().z());
            if (bounds.intersects(shared)) visit(Segment{line, &source}, bounds);
        }
    }
}

// For nonintersecting planar segments a closest pair always contains an endpoint.
// This also handles collinear overlap when Line::intersection returns false.
double centerline_distance(const Line &a, const Line &b, Point &location)
{
    if (a.intersection(b, &location)) return 0.;
    double best = std::numeric_limits<double>::infinity();
    auto probe = [&](const Line &line, const Point &point) {
        Point foot;
        const double squared = line.distance_to_squared(point, &foot);
        if (squared < best) {
            best = squared;
            location = foot;
        }
    };
    probe(a, b.a);
    probe(a, b.b);
    probe(b, a.a);
    probe(b, a.b);
    return unscale<double>(std::sqrt(best));
}

std::string name(const Instance &placed, const ExtrusionPath &path)
{
    const auto label = placed.object ? placed.object->model_object()->name : std::to_string(placed.object_id);
    return label + " (instance " + std::to_string(placed.index + 1) + ", " +
        ExtrusionEntity::role_to_string(path.role()) + ")";
}

void compare_instances(const Instance &left, const Instance &right, const Box &shared,
                       const std::function<void()> &cancel, bool early = false)
{
    using Tree = AABBTreeIndirect::Tree<3, double>;
    struct Entry {
        size_t index;
        Box bounds;
        size_t idx() const { return index; }
        const Box &bbox() const { return bounds; }
        Vec3d centroid() const { return bounds.center(); }
    };
    std::vector<Segment> indexed;
    std::vector<Entry> entries;
    visit_segments(left, shared, cancel, [&](const Segment &segment, const Box &bounds) {
        entries.push_back({indexed.size(), bounds});
        indexed.push_back(segment);
    });
    if (indexed.empty()) return;
    Tree tree;
    tree.build(std::move(entries));
    double maximum_edge_overlap = 0.;
    Point edge_xy;
    double edge_z = 0.;
    visit_segments(right, shared, cancel, [&](const Segment &r, const Box &bounds) {
        AABBTreeIndirect::traverse(tree, AABBTreeIndirect::intersecting(bounds), [&](const Tree::Node &node) {
            const Segment &l = indexed[node.idx];
            const double bottom = std::max(l.source->bounds.min().z(), bounds.min().z());
            const double top = std::min(l.source->bounds.max().z(), bounds.max().z());
            if (top <= bottom + EPSILON) return true;
            Point xy;
            const double distance = centerline_distance(l.line, r.line, xy);
            const double left_radius = l.source->path->width * 0.5;
            const double right_radius = r.source->path->width * 0.5;
            const double edge_overlap = left_radius + right_radius - distance;
            if (edge_overlap <= 0.) return true;
            // Separate instances may touch at the rounded shoulders of ordinary
            // beads. Reject penetration into either centerline or the spacing
            // needed by the two actual extrusion cross-sections.
            const double minimum_distance = minimum_center_distance(l.source->path->width, l.source->spacing,
                r.source->path->width, r.source->spacing);
            if (distance < minimum_distance) {
                BOOST_LOG_TRIVIAL(info) << (early ? "[K3 cap candidate] left=" : "[K3 object path conflict] left=") << name(left, *l.source->path)
                    << " right=" << name(right, *r.source->path) << " center_distance_mm=" << distance
                    << " minimum_distance_mm=" << minimum_distance << " left_width_mm=" << l.source->path->width
                    << " right_width_mm=" << r.source->path->width << " left_spacing_mm=" << l.source->spacing
                    << " right_spacing_mm=" << r.source->spacing << " left_xy_scaled=" << l.line.a.transpose()
                    << " -> " << l.line.b.transpose() << " right_xy_scaled=" << r.line.a.transpose()
                    << " -> " << r.line.b.transpose() << " common_z_mm=[" << bottom << "," << top << "]";
                std::ostringstream message;
                message << std::fixed << std::setprecision(4) << "G-code path conflict between "
                    << name(left, *l.source->path) << " and " << name(right, *r.source->path)
                    << " at plate XY (" << unscale<double>(xy.x()) << ", " << unscale<double>(xy.y())
                    << "), common Z [" << bottom << ", " << top << "] mm.";
                throw ObjectPathConflict(message.str(), left.object_id, left.index,
                                         right.object_id, right.index, xy, bottom, top,
                                         left_radius + right_radius);
            }
            if (edge_overlap > maximum_edge_overlap) {
                maximum_edge_overlap = edge_overlap;
                edge_xy = xy;
                edge_z = top;
            }
            return true;
        });
    });
    if (!early && maximum_edge_overlap > 0.)
        BOOST_LOG_TRIVIAL(info) << "[K3 object path contact] object=" << left.object_id
            << " instance=" << left.index + 1 << " other_object=" << right.object_id
            << " other_instance=" << right.index + 1 << " edge_overlap_mm=" << maximum_edge_overlap
            << " plate_x=" << unscale<double>(edge_xy.x()) << " plate_y=" << unscale<double>(edge_xy.y()) << " z=" << edge_z;
}

// Collect only the carriers that can deposit inside the final fine cell.
// No provisional execution events or references escape the current build.
bool collect_cap_paths(Instance &placed, const ModelWallPlan &model, bool include_fill,
                       double bottom, double top, const std::function<void()> &cancel)
{
    std::vector<const ExtrusionEntity *> leaves;
    std::vector<const ExtrusionPath *> paths;
    const auto collect = [&](const ExtrusionEntityCollection &entities, const ZSpan &span,
                             DepositionCrossSection section, double height) {
        if (entities.empty() || span.top_z <= bottom + EPSILON ||
            deposited_bottom_z(span, section, height) >= top - EPSILON)
            return true;
        leaves.clear();
        collect_execution_entities(entities, leaves);
        for (const ExtrusionEntity *leaf : leaves) {
            if (cancel) cancel();
            paths.clear();
            if (!collect_native_execution_paths(*leaf, paths) || !append_paths(placed, paths, span, section, height))
                return false;
        }
        return true;
    };
    if (model.walls.size() != model.wall_patches().size()) return false;
    for (size_t i = 0; i < model.walls.size(); ++i) {
        const auto &patch = model.wall_patches()[i];
        const auto &wall = model.walls[i];
        if (wall.wall_carrier_patch_id != patch.id) continue;
        const auto &span = patch.band.span;
        if (!collect(wall.perimeters, span, DepositionCrossSection::Ordinary, span.height) ||
            !collect(wall.thin_fills, span, DepositionCrossSection::Ordinary, span.height))
            return false;
    }
    if (include_fill) {
        if (model.fills.size() != model.fill_patches.size()) return false;
        for (size_t i = 0; i < model.fills.size(); ++i) {
            const auto &patch = model.fill_patches[i];
            const auto &fill = model.fills[i];
            if (fill.fill_carrier_patch_id == patch.id &&
                !collect(fill.fills, patch.band.span, fill.cross_section, fill.actual_height))
                return false;
        }
    }
    std::stable_sort(placed.paths.begin(), placed.paths.end(), [](const PlacedPath &a, const PlacedPath &b) {
        return a.bounds.max().z() < b.bounds.max().z();
    });
    return !placed.paths.empty();
}

} // namespace

std::optional<ObjectPathConflict> find_model_cap_conflict(
    const ModelWallPlan &lower, const Point &lower_shift, const ModelWallPlan &upper, const Point &upper_shift,
    double fine_height, const std::function<void()> &cancel)
{
    if (lower.grid.print_z.empty() || upper.grid.print_z.empty() || fine_height <= EPSILON ||
        lower.grid.print_z.back() >= upper.grid.print_z.back() - EPSILON)
        return std::nullopt;
    const double top = lower.grid.print_z.back(), bottom = top - fine_height;
    Instance a{lower.evidence.object_id, nullptr, 0, lower_shift, {}, {}};
    Instance b{upper.evidence.object_id, nullptr, 0, upper_shift, {}, {}};
    if (!collect_cap_paths(a, lower, true, bottom, top, cancel) ||
        !collect_cap_paths(b, upper, false, bottom, top, cancel))
        return std::nullopt;
    const Box shared = a.bounds.intersection(b.bounds);
    if (shared.isEmpty()) return std::nullopt;
    try {
        compare_instances(a, b, shared, cancel, true);
    } catch (const ObjectPathConflict &hit) {
        if (std::abs(hit.top_z - top) <= EPSILON && std::abs(hit.bottom_z - bottom) <= EPSILON)
            return hit;
    }
    return std::nullopt;
}

void check_placed_execution_paths(const PreparedExecutionInput &input, const std::function<void()> &cancel)
{
    std::map<std::pair<size_t, size_t>, Instance> instances;
    const Point origin = Point::new_scale(input.source_plate_origin.head<2>());
    for (const auto &object : input.objects)
        for (size_t i = 0; i < object.instances.size(); ++i)
            instances.emplace(std::make_pair(object.source_object_id, i),
                Instance{object.source_object_id, object.export_object.get(), i, object.instances[i].shift - origin, {}, {}});
    if (instances.size() < 2) return;
    std::vector<const ExtrusionPath *> paths;
    for (const auto &event : input.plan.events) {
        if (cancel) cancel();
        if (!event.layer || !event.deposition) continue;
        const auto found = instances.find({event.layer->object_id, event.layer->instance_index});
        if (found == instances.end() || event.deposition->path.index >= input.paths.size())
            throw SlicingError("Object collision check has an invalid placed path reference.");
        auto &instance = found->second;
        const auto &deposition = *event.deposition;
        const auto &binding = input.paths[deposition.path.index];
        paths.clear();
        if (!binding.entity || !collect_native_execution_paths(*binding.entity, paths))
            throw SlicingError("Object collision check requires bound native planar paths.");
        if (!append_paths(instance, paths, deposition.span, deposition.cross_section, deposition.actual_height))
            throw SlicingError("Object collision check requires native linear XY segments.");
    }
    for (auto a = instances.begin(); a != instances.end(); ++a)
        for (auto b = std::next(a); b != instances.end(); ++b) {
            if (cancel) cancel();
            const Box shared = a->second.bounds.intersection(b->second.bounds);
            if (!shared.isEmpty()) compare_instances(a->second, b->second, shared, cancel);
        }
}

std::optional<ObjectPathConflict> find_placed_execution_path_conflict(
    const PreparedExecutionInput &input, const std::function<void()> &cancel)
{
    try {
        check_placed_execution_paths(input, cancel);
    } catch (const ObjectPathConflict &conflict) {
        return conflict;
    }
    return std::nullopt;
}

} // namespace Slic3r::MultiDiameter
