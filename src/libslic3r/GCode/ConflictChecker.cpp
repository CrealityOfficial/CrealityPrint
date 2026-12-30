#include "ConflictChecker.hpp"

#include <tbb/parallel_for.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <functional>

namespace Slic3r {

namespace RasterizationImpl {
using IndexPair = std::pair<int64_t, int64_t>;
using Grids     = std::vector<IndexPair>;

inline IndexPair point_map_grid_index(const Point &pt, int64_t xdist, int64_t ydist)
{
    auto x = pt.x() / xdist;
    auto y = pt.y() / ydist;
    return std::make_pair(x, y);
}

inline bool nearly_equal(const Point &p1, const Point &p2) { return std::abs(p1.x() - p2.x()) < SCALED_EPSILON && std::abs(p1.y() - p2.y()) < SCALED_EPSILON; }

inline Grids line_rasterization(const Line &line, int64_t xdist = scale_(1), int64_t ydist = scale_(1))
{
    Grids     res;
    Point     rayStart     = line.a;
    Point     rayEnd       = line.b;
    IndexPair currentVoxel = point_map_grid_index(rayStart, xdist, ydist);
    IndexPair firstVoxel   = currentVoxel;
    IndexPair lastVoxel    = point_map_grid_index(rayEnd, xdist, ydist);

    Point ray = rayEnd - rayStart;

    double stepX = ray.x() >= 0 ? 1 : -1;
    double stepY = ray.y() >= 0 ? 1 : -1;

    double nextVoxelBoundaryX = (currentVoxel.first + stepX) * xdist;
    double nextVoxelBoundaryY = (currentVoxel.second + stepY) * ydist;

    if (stepX < 0) { nextVoxelBoundaryX += xdist; }
    if (stepY < 0) { nextVoxelBoundaryY += ydist; }

    double tMaxX = ray.x() != 0 ? (nextVoxelBoundaryX - rayStart.x()) / ray.x() : DBL_MAX;
    double tMaxY = ray.y() != 0 ? (nextVoxelBoundaryY - rayStart.y()) / ray.y() : DBL_MAX;

    double tDeltaX = ray.x() != 0 ? static_cast<double>(xdist) / ray.x() * stepX : DBL_MAX;
    double tDeltaY = ray.y() != 0 ? static_cast<double>(ydist) / ray.y() * stepY : DBL_MAX;

    res.push_back(currentVoxel);

    double tx = tMaxX;
    double ty = tMaxY;

    while (lastVoxel != currentVoxel) {
        if (lastVoxel.first == currentVoxel.first) {
            for (int64_t i = currentVoxel.second; i != lastVoxel.second; i += (int64_t) stepY) {
                currentVoxel.second += (int64_t) stepY;
                res.push_back(currentVoxel);
            }
            break;
        }
        if (lastVoxel.second == currentVoxel.second) {
            for (int64_t i = currentVoxel.first; i != lastVoxel.first; i += (int64_t) stepX) {
                currentVoxel.first += (int64_t) stepX;
                res.push_back(currentVoxel);
            }
            break;
        }

        if (tx < ty) {
            currentVoxel.first += (int64_t) stepX;
            tx += tDeltaX;
        } else {
            currentVoxel.second += (int64_t) stepY;
            ty += tDeltaY;
        }
        res.push_back(currentVoxel);
        if (res.size() >= 100000) { // bug
            assert(0);
        }
    }

    return res;
}
} // namespace RasterizationImpl

void LinesBucketQueue::emplace_back_bucket(const ExtrusionLayers &els, const void *objPtr, Point offset)
{
    if (els.empty())
        return;
    // A deque keeps the pointers in the priority queue stable on insertion.
    line_buckets.emplace_back(els, objPtr, offset);
    line_bucket_ptr_queue.push(&line_buckets.back());
}

// remove lowest and get the current bottom z
float LinesBucketQueue::getCurrBottomZ()
{
    auto lowest = line_bucket_ptr_queue.top();
    line_bucket_ptr_queue.pop();
    float                      layerBottomZ = lowest->curBottomZ();
    std::vector<LinesBucket *> lowests;
    lowests.push_back(lowest);

    while (!line_bucket_ptr_queue.empty() && line_bucket_ptr_queue.top()->curBottomZ() <= layerBottomZ + EPSILON) {
        lowests.push_back(line_bucket_ptr_queue.top());
        line_bucket_ptr_queue.pop();
    }

    for (LinesBucket *bp : lowests) {
        bp->raise();
        if (bp->valid()) { line_bucket_ptr_queue.push(bp); }
    }
    return layerBottomZ;
}

LineWithIDs LinesBucketQueue::getCurLines() const
{
    LineWithIDs lines;
    if (!valid())
        return lines;
    const float bottom_z = line_bucket_ptr_queue.top()->curBottomZ();
    for (const LinesBucket &bucket : line_buckets)
        bucket.append_lines_at(bottom_z, lines);
    return lines;
}

void getExtrusionPathsFromEntity(const ExtrusionEntityCollection *entity, ExtrusionPaths &paths)
{
    std::function<void(const ExtrusionEntityCollection *, ExtrusionPaths &)> getExtrusionPathImpl = [&](const ExtrusionEntityCollection *entity, ExtrusionPaths &paths) {
        for (auto entityPtr : entity->entities) {
            if (const ExtrusionEntityCollection *collection = dynamic_cast<ExtrusionEntityCollection *>(entityPtr)) {
                getExtrusionPathImpl(collection, paths);
            } else if (const ExtrusionPath *path = dynamic_cast<ExtrusionPath *>(entityPtr)) {
                paths.push_back(*path);
            } else if (const ExtrusionMultiPath *multipath = dynamic_cast<ExtrusionMultiPath *>(entityPtr)) {
                for (const ExtrusionPath &path : multipath->paths) { paths.push_back(path); }
            } else if (const ExtrusionLoop *loop = dynamic_cast<ExtrusionLoop *>(entityPtr)) {
                for (const ExtrusionPath &path : loop->paths) { paths.push_back(path); }
            }
        }
    };
    getExtrusionPathImpl(entity, paths);
}

ExtrusionLayers getExtrusionPathsFromLayer(const LayerRegionPtrs layerRegionPtrs)
{
    ExtrusionLayers perimeters; // periments and infills
    perimeters.resize(layerRegionPtrs.size());
    int i = 0;
    for (LayerRegion *regionPtr : layerRegionPtrs) {
        perimeters[i].layer    = regionPtr->layer();
        perimeters[i].bottom_z = regionPtr->layer()->bottom_z();
        perimeters[i].height   = regionPtr->layer()->height;
        getExtrusionPathsFromEntity(&regionPtr->perimeters, perimeters[i].paths);
        getExtrusionPathsFromEntity(&regionPtr->fills, perimeters[i].paths);
        ++i;
    }
    return perimeters;
}

ExtrusionLayer getExtrusionPathsFromSupportLayer(SupportLayer *supportLayer)
{
    ExtrusionLayer el;
    getExtrusionPathsFromEntity(&supportLayer->support_fills, el.paths);
    el.layer    = supportLayer;
    el.bottom_z = supportLayer->bottom_z();
    el.height   = supportLayer->height;
    return el;
}

ObjectExtrusions getAllLayersExtrusionPathsFromObject(PrintObject *obj)
{
    ObjectExtrusions oe;

    for (auto layerPtr : obj->layers()) {
        auto perimeters = getExtrusionPathsFromLayer(layerPtr->regions());
        oe.perimeters.insert(oe.perimeters.end(), std::make_move_iterator(perimeters.begin()), std::make_move_iterator(perimeters.end()));
    }

    for (auto supportLayerPtr : obj->support_layers()) { oe.support.push_back(getExtrusionPathsFromSupportLayer(supportLayerPtr)); }

    return oe;
}

namespace {
// Centerlines can occupy different grid cells even when their beads overlap.
struct SupportSegment {
    BoundingBox box;
    const LineWithID *line;
};

ConflictComputeOpt sweep_support_segments(std::vector<SupportSegment> &segments)
{
    std::sort(segments.begin(), segments.end(), [](const SupportSegment &a, const SupportSegment &b) {
        return a.box.min.x() < b.box.min.x();
    });
    for (auto a = segments.begin(); a != segments.end(); ++a) {
        for (auto b = a + 1; b != segments.end() && b->box.min.x() <= a->box.max.x(); ++b) {
            if (a->line->_id == b->line->_id || !a->box.overlap(b->box))
                continue;
            if (auto hit = ConflictChecker::line_intersect(*a->line, *b->line))
                return hit;
        }
    }
    return {};
}

ConflictComputeOpt find_support_overlap(const LineWithIDs &lines)
{
    // Each instance emits its support paths together. Discard separated
    // groups before sorting any segments, especially for full build plates.
    struct Group {
        const void *id;
        BoundingBox box;
        size_t begin, end;
    };
    std::vector<Group> groups;
    std::vector<SupportSegment> supports;
    for (const LineWithID &line : lines) {
        if (!is_support(line._role) || line._width <= 0.f || line._line.a == line._line.b)
            continue;
        const coord_t radius = coord_t(std::ceil(scale_(0.5 * line._width)));
        const Point pad(radius, radius);
        const BoundingBox box(line._line.a.cwiseMin(line._line.b) - pad, line._line.a.cwiseMax(line._line.b) + pad);
        if (groups.empty() || groups.back().id != line._id)
            groups.push_back({line._id, box, supports.size(), supports.size()});
        else
            groups.back().box.merge(box);
        supports.push_back({box, &line});
        groups.back().end = supports.size();
    }

    std::vector<SupportSegment> candidates;
    auto collect = [&](const Group &group, const BoundingBox &other) {
        for (size_t i = group.begin; i < group.end; ++i)
            if (supports[i].box.overlap(other))
                candidates.push_back(supports[i]);
    };
    for (auto left = groups.begin(); left != groups.end(); ++left) {
        for (auto right = left + 1; right != groups.end(); ++right) {
            if (left->id == right->id || !left->box.overlap(right->box))
                continue;
            candidates.clear();
            collect(*left, right->box);
            if (candidates.empty())
                continue;
            const size_t count = candidates.size();
            collect(*right, left->box);
            if (candidates.size() == count)
                continue;
            if (auto hit = sweep_support_segments(candidates))
                return hit;
        }
    }
    return {};
}
} // namespace

ConflictComputeOpt ConflictChecker::find_inter_of_lines(const LineWithIDs &lines)
{
    using namespace RasterizationImpl;
    if (auto hit = find_support_overlap(lines))
        return hit;
    if (std::all_of(lines.begin(), lines.end(), [](const LineWithID &line) { return is_support(line._role); }))
        return {};

    // Consecutive runs preserve the original candidate order, while an entire
    // run from the same object can be rejected without visiting its segments.
    struct LineRuns {
        // [run length, line index, ...] in original insertion order.
        // One flat allocation per cell; no allocation per object/run.
        std::vector<int> entries;
        size_t last_run = 0;
    };
    std::map<IndexPair, LineRuns> indexToLine;

    for (int i = 0; i < lines.size(); ++i) {
        const LineWithID &l1      = lines[i];
        auto              indexes = line_rasterization(l1._line);
        for (auto index : indexes) {
            auto& cell = indexToLine[index];
            auto& entries = cell.entries;
            for (size_t run = 0; run < entries.size();) {
                const size_t end = run + 1 + size_t(entries[run]);
                if (lines[entries[run + 1]]._id != l1._id) {
                    for (size_t candidate = run + 1; candidate < end; ++candidate) {
                        const LineWithID& l2 = lines[entries[candidate]];
                        if (is_support(l1._role) && is_support(l2._role))
                            continue; // Support pairs were checked with their extrusion widths.
                        if (auto interRes = line_intersect(l1, l2); interRes.has_value()) { return interRes; }
                    }
                }
                run = end;
            }
            if (entries.empty() || lines[entries[cell.last_run + 1]]._id != l1._id) {
                cell.last_run = entries.size();
                entries.push_back(0);
            }
            entries.push_back(i);
            ++entries[cell.last_run];
        }
    }
    return {};
}

ConflictResultOpt ConflictChecker::find_inter_of_lines_in_diff_objs(PrintObjectPtrs                      objs,
                                                                    std::optional<const FakeWipeTower *> wtdptr) // find the first intersection point of lines in different objects
{
    if (!wtdptr && (objs.empty() || (objs.size() == 1 && objs.front()->instances().size() <= 1)))
        return {};

    std::vector<ObjectExtrusions> object_layers;
    object_layers.reserve(objs.size());
    ExtrusionLayers wtels;
    LinesBucketQueue conflictQueue;
    if (wtdptr) {
        const FakeWipeTower *tower = *wtdptr;
        auto wtpaths = tower->getFakeExtrusionPathsFromWipeTower2();
        wtels.type = ExtrusionLayersType::WIPE_TOWER;
        for (size_t i = 0; i < wtpaths.size(); ++i) {
            if (wtpaths[i].empty())
                continue;
            const float height = wtpaths[i].front().height;
            wtels.push_back({std::move(wtpaths[i]), nullptr, height * float(i), height});
        }
        conflictQueue.emplace_back_bucket(wtels, tower, {tower->plate_origin.x(), tower->plate_origin.y()});
    }
    for (PrintObject *obj : objs) {
        const auto &layers = object_layers.emplace_back(getAllLayersExtrusionPathsFromObject(obj));
        for (const PrintInstance &instance : obj->instances()) {
            conflictQueue.emplace_back_bucket(layers.perimeters, &instance, instance.shift);
            conflictQueue.emplace_back_bucket(layers.support, &instance, instance.shift);
        }
    }

    // Bound the memory used by translated copies. Check the first layer
    // immediately, then process subsequent layers in ascending batches.
    constexpr size_t batch_size = 64;
    std::vector<LineWithIDs> layersLines;
    std::vector<float> bottomZs;
    size_t limit = 1;
    while (conflictQueue.valid()) {
        layersLines.clear();
        bottomZs.clear();
        while (conflictQueue.valid() && layersLines.size() < limit) {
            layersLines.push_back(conflictQueue.getCurLines());
            bottomZs.push_back(conflictQueue.getCurrBottomZ());
        }
        limit = batch_size;
        std::vector<ConflictComputeOpt> hits(layersLines.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, hits.size()), [&](const tbb::blocked_range<size_t> &range) {
            for (size_t i = range.begin(); i < range.end(); ++i) {
                hits[i] = find_inter_of_lines(layersLines[i]);
                if (hits[i])
                    break;
            }
        });

        const auto first = std::find_if(hits.begin(), hits.end(), [](const ConflictComputeOpt &hit) { return hit.has_value(); });
        if (first == hits.end())
            continue;
        const auto &hit = **first;
        const float z = bottomZs[first - hits.begin()];
        if (wtdptr && (hit._obj1 == *wtdptr || hit._obj2 == *wtdptr)) {
            const auto *instance = static_cast<const PrintInstance *>(hit._obj1 == *wtdptr ? hit._obj2 : hit._obj1);
            const PrintObject *obj = instance->print_object;
            return ConflictResult("WipeTower", obj->model_object()->name, z, nullptr, obj);
        }
        const PrintObject *obj1 = static_cast<const PrintInstance *>(hit._obj1)->print_object;
        const PrintObject *obj2 = static_cast<const PrintInstance *>(hit._obj2)->print_object;
        return ConflictResult(obj1->model_object()->name, obj2->model_object()->name, z, obj1, obj2);
    }
    return {};
}

ToolpathOutsideResultOpt ConflictChecker::find_toolpath_outside(const PrintObjectPtrs&                     objs,
                                                                const Polygons&                            bed_poly)
{
    if (bed_poly.empty() || objs.empty())
        return std::nullopt;

    std::mutex                           result_mutex;
    std::optional<ToolpathOutsideResult> result = std::nullopt;

    BoundingBox rectangular_bed;
    if (bed_poly.size() == 1 && bed_poly.front().points.size() == 4) {
        const auto& points = bed_poly.front().points;
        const BoundingBox bounds = get_extents(bed_poly.front());
        bool rectangle = bounds.min.x() < bounds.max.x() && bounds.min.y() < bounds.max.y();
        unsigned corners = 0;
        for (size_t i = 0; i < points.size(); ++i) {
            const Point& p = points[i];
            const Point& next = points[(i + 1) % points.size()];
            rectangle &= (p.x() == bounds.min.x() || p.x() == bounds.max.x()) &&
                         (p.y() == bounds.min.y() || p.y() == bounds.max.y()) &&
                         ((p.x() == next.x()) != (p.y() == next.y()));
            corners |= 1u << ((p.x() == bounds.max.x() ? 1 : 0) + (p.y() == bounds.max.y() ? 2 : 0));
        }
        if (rectangle && corners == 15)
            rectangular_bed = bounds;
    }

    auto is_point_inside_bed = [&](const Point& p) {
        for (const Polygon& poly : bed_poly) {
            if (poly.contains(p)) {
                return true;
            }
        }
        return false;
    };

    tbb::parallel_for(tbb::blocked_range<size_t>(0, objs.size()), [&](const tbb::blocked_range<size_t>& range) {
        {
            std::lock_guard<std::mutex> lock(result_mutex);
            if (result.has_value())
                return;
        }

        for (size_t i = range.begin(); i < range.end(); ++i) {
            {
                std::lock_guard<std::mutex> lock(result_mutex);
                if (result.has_value())
                    return;
            }

            PrintObject* obj = objs[i];
            ObjectExtrusions obj_extrusions = getAllLayersExtrusionPathsFromObject(obj);
            BoundingBox path_bounds;
            if (rectangular_bed.defined) {
                auto merge_bounds = [&](const ExtrusionLayers& layers) {
                    for (const auto& layer : layers)
                        for (const auto& path : layer.paths)
                            for (const Point& point : path.polyline.points)
                                path_bounds.merge(point);
                };
                merge_bounds(obj_extrusions.perimeters);
                merge_bounds(obj_extrusions.support);
            }

            for (const PrintInstance& instance : obj->instances()) {
                // printable_area is plate-local, while instance.shift includes the
                // plate's scene offset. Compare toolpaths in the bed's coordinates.
                const Point shift = instance.shift_without_plate_offset();
                // Strict interior only: boundary points retain Polygon::contains semantics.
                if (rectangular_bed.defined && path_bounds.defined &&
                    path_bounds.min.x() + shift.x() > rectangular_bed.min.x() &&
                    path_bounds.min.y() + shift.y() > rectangular_bed.min.y() &&
                    path_bounds.max.x() + shift.x() < rectangular_bed.max.x() &&
                    path_bounds.max.y() + shift.y() < rectangular_bed.max.y())
                    continue;

                auto check_layers = [&](const ExtrusionLayers& layers) -> bool {
                    for (const auto& layer : layers) {
                        for (const auto& path : layer.paths) {
                            for (const Point& pt_local : path.polyline.points) {
                                Point pt_bed = pt_local + shift;

                                if (!is_point_inside_bed(pt_bed)) {
                                    return true; 
                                }
                            }
                        }
                    }
                    return false;
                };

                bool is_outside = check_layers(obj_extrusions.perimeters) || check_layers(obj_extrusions.support);

                if (is_outside) {
                    std::lock_guard<std::mutex> lock(result_mutex);
                    if (!result.has_value()) {
                        const void* ptr1 = static_cast<const void*>(obj);
                        result           = std::make_optional<ToolpathOutsideResult>(obj->model_object()->name, ptr1);
                    }
                    return; 
                }
            }
        }
    });

    return result;
}

ConflictComputeOpt ConflictChecker::line_intersect(const LineWithID &l1, const LineWithID &l2)
{
    if (l1._id == l2._id)
        return {};

    Point inter;
    if (is_support(l1._role) && is_support(l2._role)) {
        if (l1._width <= 0.f || l2._width <= 0.f || l1._line.a == l1._line.b || l2._line.a == l2._line.b)
            return {};
        // Allow a shallow contact of up to 10% of the narrower bead.
        constexpr double contact_fraction = 0.1;
        const double tolerance = contact_fraction * std::min(l1._width, l2._width);
        const double reach = std::round(scale_(0.5 * (double(l1._width) + l2._width) - tolerance));
        const double reach_sq = reach * reach;
        // For disjoint segments, the closest pair includes an endpoint.
        if (l1._line.intersection(l2._line, &inter) ||
            l1._line.distance_to_squared(l2._line.a) < reach_sq ||
            l1._line.distance_to_squared(l2._line.b) < reach_sq ||
            l2._line.distance_to_squared(l1._line.a) < reach_sq ||
            l2._line.distance_to_squared(l1._line.b) < reach_sq)
            return ConflictComputeResult(l1._id, l2._id);
        return {};
    }

    constexpr double OTHER_THRESHOLD = 0.01;
    if (l1._line.intersection(l2._line, &inter)) {
        double dist1 = std::min(unscale(Point(l1._line.a - inter)).norm(), unscale(Point(l1._line.b - inter)).norm());
        double dist2 = std::min(unscale(Point(l2._line.a - inter)).norm(), unscale(Point(l2._line.b - inter)).norm());
        if (std::min(dist1, dist2) > OTHER_THRESHOLD)
            return ConflictComputeResult(l1._id, l2._id);
    }
    return {};
}

} // namespace Slic3r
