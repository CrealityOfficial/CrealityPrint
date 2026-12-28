#include "ClipperUtils.hpp"
#include "GCode/PrintExecutionConflict.hpp"
#include "ModelVolume.hpp"
#include "MultiDiameterContactGrid.hpp"
#include "Print.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <vector>

namespace Slic3r {
namespace {

using MultiDiameter::ContactInterval;

struct ObjectContact {
    const PrintObject *lower;
    const PrintObject *upper;
    ContactInterval interval;
    bool at_collision;
    bool shared_at_collision;
    // Common coverage of every lower instance, expressed in lower-object XY.
    ExPolygons lower_exclusion;
};

struct Faces {
    double top_z = -std::numeric_limits<double>::infinity();
    Polygons roof;
    std::map<int64_t, Polygons> floors;
};

// The same centered mesh transform is used by PrintObject::slice_volumes.
// Keep only terminal roofs. An internal horizontal shelf does not establish
// which of two objects finishes at the proposed handoff.
Faces horizontal_faces(const PrintObject &object, const std::function<void()> &cancel)
{
    Faces faces;
    for (const ModelVolume *volume : object.model_object()->volumes) {
        if (!volume->is_model_part()) continue;
        const auto &mesh = volume->mesh().its;
        if (mesh.indices.empty()) continue;
        const Transform3d transform = object.trafo_centered() * volume->get_matrix();
        const bool mirrored = transform.linear().determinant() < 0.;
        std::vector<Vec3d> vertices;
        vertices.reserve(mesh.vertices.size());
        double top = -std::numeric_limits<double>::infinity();
        for (const auto &vertex : mesh.vertices) {
            if ((vertices.size() % 4096) == 0 && cancel) cancel();
            const Vec3d point = transform * vertex.cast<double>();
            top = std::max(top, point.z());
            vertices.push_back(point);
        }
        if (top > faces.top_z + EPSILON) faces.roof.clear();
        faces.top_z = std::max(faces.top_z, top);
        size_t index = 0;
        for (const auto &tri : mesh.indices) {
            if ((index++ % 4096) == 0 && cancel) cancel();
            const Vec3d &a = vertices[tri[0]], &b = vertices[tri[1]], &c = vertices[tri[2]];
            const double low = std::min({a.z(), b.z(), c.z()});
            if (std::max({a.z(), b.z(), c.z()}) - low > EPSILON || low <= 0.) continue;
            const double orientation = (b.x() - a.x()) * (c.y() - a.y()) - (b.y() - a.y()) * (c.x() - a.x());
            if (orientation == 0.) continue;
            const bool up = (orientation > 0.) != mirrored;
            if (up && faces.top_z - low > EPSILON) continue;
            Polygon polygon{Point::new_scale(a), Point::new_scale(b), Point::new_scale(c)};
            if (orientation < 0.) polygon.reverse();
            if (up)
                faces.roof.push_back(std::move(polygon));
            else
                faces.floors[std::llround(low / EPSILON)].push_back(std::move(polygon));
        }
    }
    faces.roof = union_(faces.roof);
    return faces;
}

// A downward triangle inside a second solid of the same object, or removed
// by a negative volume, is not an exposed floor. Use exact mesh cross sections
// only after the two projected faces have a positive-area intersection.
Polygons solid_section(const PrintObject &object, const float z, const std::function<void()> &cancel)
{
    Polygons positive, negative;
    for (const ModelVolume *volume : object.model_object()->volumes) {
        if (cancel) cancel();
        if (!volume->is_model_part() && !volume->is_negative_volume()) continue;
        MeshSlicingParams params;
        params.trafo = object.trafo_centered() * volume->get_matrix();
        Polygons section = slice_mesh(volume->mesh().its, z, params);
        if (params.trafo.linear().determinant() < 0.) polygons_reverse(section);
        polygons_append(volume->is_model_part() ? positive : negative, std::move(section));
    }
    return negative.empty() ? union_(positive) : diff(positive, negative);
}

Polygons shifted(const Polygons &polygons, const Point &delta)
{
    Polygons result = polygons;
    for (Polygon &polygon : result) polygon.translate(delta);
    return result;
}

// Any clipping of a PrintObject is shared by all its placements.
ExPolygons common_instance_coverage(const std::vector<Polygons> &covered)
{
    if (covered.empty()) return {};
    ExPolygons common = union_ex(covered.front());
    for (size_t i = 1; i < covered.size() && !common.empty(); ++i)
        common = intersection_ex(common, union_ex(covered[i]));
    return common;
}

bool near_coverage(const ExPolygons &areas, const Point &where, const double reach)
{
    return std::any_of(areas.begin(), areas.end(), [&](const ExPolygon &area) {
        return area.contains(where) || area.on_boundary(where, reach);
    });
}

std::vector<ObjectContact> collect_object_contact_intervals(const Print &print, const MultiDiameter::ObjectPathConflict &conflict,
                                                            const std::function<void()> &cancel, bool extend_search = false)
{
    // The checker reports a plate-local closest point on one centerline.
    // Our clipped mesh polygons are in the upper object's centered XY frame.
    const Point world_xy = conflict.plate_xy + Point::new_scale(print.get_plate_origin().head<2>());
    const double reach = scale_(conflict.reach_mm);
    auto involved = [&](const PrintObject *object) {
        return object->id().id == conflict.first_object || object->id().id == conflict.second_object;
    };
    std::map<const PrintObject *, Faces> meshes;
    auto faces = [&](const PrintObject *object) -> const Faces & {
        auto inserted = meshes.try_emplace(object);
        if (inserted.second) inserted.first->second = horizontal_faces(*object, cancel);
        return inserted.first->second;
    };
    std::map<const PrintObject *, std::map<float, Polygons>> sections;
    auto section = [&](const PrintObject *object, const double z) -> const Polygons & {
        auto inserted = sections[object].try_emplace(float(z));
        if (inserted.second) inserted.first->second = solid_section(*object, float(z), cancel);
        return inserted.first->second;
    };
    std::vector<ObjectContact> result;
    for (const PrintObject *lower : print.objects()) {
        for (const PrintObject *upper : print.objects()) {
            if (cancel) cancel();
            if (lower == upper || (!involved(lower) && !involved(upper))) continue;
            const auto &lo = lower->slicing_parameters(), &hi = upper->slicing_parameters();
            if (!lo.valid || !hi.valid || std::abs(lo.object_print_z_min - hi.object_print_z_min) > EPSILON) continue;
            const double fine_height = std::min(lo.layer_height, hi.layer_height);
            if (fine_height <= EPSILON) continue;
            struct Placement {
                size_t lower_instance;
                Point delta;
                Point upper_xy;
                bool reported_pair;
            };
            std::vector<Placement> placements;
            for (size_t i = 0; i < lower->instances().size(); ++i) {
                const auto &a = lower->instances()[i];
                for (size_t j = 0; j < upper->instances().size(); ++j) {
                    const auto &b = upper->instances()[j];
                    const Point delta = a.shift - b.shift;
                    BoundingBox bounds = lower->bounding_box();
                    if (!bounds.defined) continue;
                    bounds.translate(delta.x(), delta.y());
                    if (!bounds.overlap(upper->bounding_box())) continue;
                    const bool forward = lower->id().id == conflict.first_object && i == conflict.first_instance &&
                                         upper->id().id == conflict.second_object && j == conflict.second_instance;
                    const bool reverse = lower->id().id == conflict.second_object && i == conflict.second_instance &&
                                         upper->id().id == conflict.first_object && j == conflict.first_instance;
                    placements.push_back({i, delta, world_xy - b.shift, forward || reverse});
                }
            }
            if (placements.empty()) continue;
            const Faces &bottom = faces(lower), &top = faces(upper);
            if (bottom.roof.empty() || top.top_z <= bottom.top_z + EPSILON) continue;
            const double roof = bottom.top_z;
            // Only a measured conflict can extend the normal one-cell search.
            // Deeper intersections must still be reported to the user.
            double depth = fine_height;
            if (extend_search) {
                const double overlap = conflict.top_z - conflict.bottom_z;
                if (overlap <= EPSILON || overlap > fine_height + EPSILON) continue;
                depth = std::min({fine_height + std::min(overlap, fine_height),
                                  double(lo.max_layer_height), double(hi.max_layer_height)});
            }
            for (auto floor = top.floors.lower_bound(std::llround((roof - depth) / EPSILON));
                 floor != top.floors.end(); ++floor) {
                const double z = double(floor->first) * EPSILON;
                if (z >= roof - EPSILON) break;
                const double middle = (roof + z) * 0.5;
                const bool same_height = std::min(roof + lo.object_print_z_min, conflict.top_z) >
                                         std::max(z + lo.object_print_z_min, conflict.bottom_z) + EPSILON;
                std::vector<Polygons> covered(lower->instances().size());
                bool found = false;
                bool at_collision = false;
                Point witness;
                for (const auto &placement : placements) {
                    Polygons common = intersection(floor->second, shifted(bottom.roof, placement.delta));
                    if (common.empty()) continue;
                    common = diff(common, section(upper, z - 2. * EPSILON));
                    if (common.empty()) continue;
                    common = intersection(common, section(upper, middle));
                    if (common.empty()) continue;
                    ExPolygons exposed = intersection_ex(common, shifted(section(lower, middle), placement.delta));
                    if (exposed.empty()) continue;
                    found = true;
                    if (same_height && placement.reported_pair && near_coverage(exposed, placement.upper_xy, reach)) {
                        at_collision = true;
                        witness = placement.upper_xy - placement.delta;
                    }
                    translate(exposed, -placement.delta);
                    polygons_append(covered[placement.lower_instance], to_polygons(std::move(exposed)));
                }
                if (!found) continue;
                // Instances of one PrintObject use the very same local slices. Only
                // a footprint present at every placement may change their source.
                ExPolygons shared = common_instance_coverage(covered);
                const bool shared_hit = at_collision && near_coverage(shared, witness, reach);
                result.push_back({lower, upper, {z, roof}, at_collision, shared_hit, std::move(shared)});
            }
        }
    }
    return result;
}

// The footprint proves a facing contact. A tapered edge or a negative volume
// may still retract at the actual lower slice plane.
ExPolygons upper_coverage_at(const PrintObject &lower, const PrintObject &upper, double z,
                             const std::function<void()> &cancel)
{
    const Polygons solid = solid_section(upper, float(z), cancel);
    std::vector<Polygons> covered(lower.instances().size());
    for (size_t i = 0; i < covered.size(); ++i) {
        if (cancel) cancel();
        for (const auto &instance : upper.instances())
            polygons_append(covered[i], shifted(solid, instance.shift - lower.instances()[i].shift));
    }
    return common_instance_coverage(covered);
}

// At a horizontal contact the last lower extrusion ends at a layer top and
// the first upper extrusion starts at a layer bottom. Midpoints select the
// source cross-sections. A shared endpoint has zero deposited overlap.
bool contact_bands_overlap(const std::vector<double> &lower, const std::vector<double> &upper,
                           const ContactInterval &contact)
{
    double lower_top = 0.;
    for (size_t i = 0; i < lower.size(); i += 2) {
        if (0.5 * (lower[i] + lower[i + 1]) > contact.roof_z)
            break;
        lower_top = lower[i + 1];
    }
    for (size_t i = 0; i < upper.size(); i += 2)
        if (0.5 * (upper[i] + upper[i + 1]) >= contact.floor_z)
            return lower_top > upper[i] + EPSILON;
    return false;
}

// Preserve the original grid around authored Z-range transitions. A range
// selects both a configuration and the material regions of its sample.
bool preserves_config_boundaries(const PrintObject &object, const std::vector<double> &before,
                                 const std::vector<double> &after)
{
    const auto &ranges = object.shared_regions()->layer_ranges;
    for (size_t r = 1; r < ranges.size(); ++r) {
        const double cut = ranges[r].layer_height_range.first;
        for (size_t i = 0; i < before.size(); i += 2) {
            if (before[i] == after[i] && before[i + 1] == after[i + 1]) continue;
            const double lower = std::min(before[i], after[i]);
            const double upper = std::max(before[i + 1], after[i + 1]);
            if (lower + EPSILON < cut && cut < upper - EPSILON) return false;
            if ((std::abs(before[i] - cut) <= EPSILON && std::abs(after[i] - cut) > EPSILON) ||
                (std::abs(before[i + 1] - cut) <= EPSILON && std::abs(after[i + 1] - cut) > EPSILON))
                return false;
        }
    }
    return true;
}

bool matches_prepared_bounds(const PreparedLayerSchedule &schedule, const std::vector<double> &bounds)
{
    if (schedule.size() * 2 != bounds.size())
        return false;
    for (size_t i = 0; i < schedule.size(); ++i)
        if (schedule[i].object_z_lower_mm != bounds[2 * i] || schedule[i].object_z_upper_mm != bounds[2 * i + 1])
            return false;
    return true;
}

} // namespace

bool Print::install_model_contact_schedules(ContactSchedules replacements)
{
    if (replacements.empty()) return false;
    std::lock_guard<std::mutex> lock(this->state_mutex());
    for (auto &[object, schedule] : replacements) {
        object->invalidate_all_steps_without_cancel();
        object->reset_zaa_slice_state();
        object->clear_support_layers();
        object->clear_layers();
        object->m_prepared_layer_schedule = std::move(schedule);
    }
    this->reset_all_steps();
    return true;
}

bool Print::prepare_model_contact_schedules(const MultiDiameter::ObjectPathConflict *conflict,
                                           std::function<bool()> *retry_at_lower_cap, ContactSchedules *deferred)
{
    ContactSchedules replacements;
    if (!conflict) {
        // A fresh plate attempt restores authored sampling after placement,
        // configuration or instance changes. Unsliced objects prepare lazily.
        for (PrintObject *object : m_objects) {
            if (const auto *old = object->prepared_layer_schedule()) {
                auto bounds = object->nominal_layer_boundaries();
                if (!matches_prepared_bounds(*old, bounds) || std::any_of(old->begin(), old->end(),
                        [](const auto &layer) { return bool(layer.model_contact_exclusion); }))
                    replacements.emplace_back(object, object->schedule_from_layer_boundaries(bounds));
            }
        }
        return install_model_contact_schedules(std::move(replacements));
    }

    if (conflict->first_object == conflict->second_object) return false;
    std::map<const PrintObject *, std::vector<double>> grids;
    for (PrintObject *object : m_objects) {
        const auto *schedule = object->prepared_layer_schedule();
        if (!schedule) return false;
        auto &bounds = grids[object];
        bounds.reserve(2 * schedule->size());
        for (const auto &layer : *schedule) {
            bounds.push_back(layer.object_z_lower_mm);
            bounds.push_back(layer.object_z_upper_mm);
        }
    }

    const auto cancel = [this] { this->throw_if_canceled(); };
    auto contacts = collect_object_contact_intervals(*this, *conflict, cancel);
    // A contact elsewhere on this plate must not block the local search.
    const bool local_cut = retry_at_lower_cap &&
        std::none_of(contacts.begin(), contacts.end(), [](const auto &p) { return p.at_collision; });
    if (local_cut)
        contacts = collect_object_contact_intervals(*this, *conflict, cancel, true);
    // Nearby floors of the same solid may share a fixed cap. Choose the
    // lowest witnessed floor, then intersect each face at its own sample.
    // Never combine different placements, owners or movable grid proposals.
    const ObjectContact *witness = nullptr;
    if (local_cut || deferred) {
        for (const auto &p : contacts) {
            if (!p.at_collision) continue;
            if (!p.shared_at_collision) return false;
            if (witness && (!local_cut || p.lower != witness->lower || p.upper != witness->upper ||
                            p.interval.roof_z != witness->interval.roof_z))
                return false;
            if (!witness || p.interval.floor_z < witness->interval.floor_z)
                witness = &p;
        }
        if (!witness || (deferred && (witness->lower->id().id != conflict->first_object ||
                                     witness->upper->id().id != conflict->second_object)))
            return false;
    }
    for (const auto &pair : contacts) {
        this->throw_if_canceled();
        if (!pair.at_collision || (witness && &pair != witness)) continue;
        const auto &lower = grids.at(pair.lower);
        const auto &upper = grids.at(pair.upper);
        if (!contact_bands_overlap(lower, upper, pair.interval)) continue;

        auto new_lower = lower, new_upper = upper;
        const auto &lo = pair.lower->slicing_parameters(), &hi = pair.upper->slicing_parameters();
        double seam = MultiDiameter::priority_contact_z(pair.interval);
        const bool priority = retry_at_lower_cap && pair.shared_at_collision &&
            MultiDiameter::rephase_priority_contact_layers(new_lower, pair.interval, lo.min_layer_height,
                lo.max_layer_height, true, pair.lower->config().precise_z_height.value) &&
            MultiDiameter::rephase_priority_contact_layers(new_upper, pair.interval, hi.min_layer_height,
                hi.max_layer_height, false, pair.upper->config().precise_z_height.value) &&
            preserves_config_boundaries(*pair.lower, lower, new_lower) &&
            preserves_config_boundaries(*pair.upper, upper, new_upper);
        if (local_cut) {
            // No movable boundary on either side: keep both original grids
            // and give the upper object only its footprint in each shared cell.
            const double bottom = conflict->bottom_z - lo.object_print_z_min;
            const double top = conflict->top_z - lo.object_print_z_min;
            if (priority ||
                !MultiDiameter::aligned_contact_cap(lower, upper, pair.interval, bottom, top, EPSILON, seam))
                continue;
            new_upper = upper;
            if (MultiDiameter::rephase_upper_above_unchanged_lower(lower, new_upper, pair.interval,
                    hi.min_layer_height, hi.max_layer_height, pair.upper->config().precise_z_height.value))
                continue;
            new_lower = lower;
            new_upper = upper;
        } else if (!priority) {
            if (deferred) return false;
            // A shared slice cannot take material from an uncovered duplicate.
            // Keep the entire lower object as sliced and start its neighbor at
            // the existing cap, if that Z is printable for the upper object.
            new_lower = lower;
            new_upper = upper;
            if (!MultiDiameter::rephase_upper_above_unchanged_lower(lower, new_upper, pair.interval,
                    hi.min_layer_height, hi.max_layer_height, pair.upper->config().precise_z_height.value, &seam) ||
                contact_bands_overlap(lower, new_upper, pair.interval) ||
                !preserves_config_boundaries(*pair.upper, upper, new_upper))
                continue;
        }

        // A subsequent collision can add a cut, but cannot move the physical
        // interval of an earlier one without recomputing the earlier contact.
        const auto displaces_cut = [](const PrintObject &object, const std::vector<double> &bounds) {
            const auto &old = *object.prepared_layer_schedule();
            for (size_t i = 0; i < old.size(); ++i)
                if (old[i].model_contact_exclusion && (old[i].object_z_lower_mm != bounds[2 * i] ||
                    old[i].object_z_upper_mm != bounds[2 * i + 1])) return true;
            return false;
        };
        if (displaces_cut(*pair.lower, new_lower) || displaces_cut(*pair.upper, new_upper))
            continue;

        // Two close contacts may share layer boundaries. Commit both schedules
        // together only if every previously separated neighbor stays separated.
        const auto proposed = [&](const PrintObject *object) -> const std::vector<double> & {
            if (object == pair.lower) return new_lower;
            if (object == pair.upper) return new_upper;
            return grids.at(object);
        };
        const bool breaks_neighbor = std::any_of(contacts.begin(), contacts.end(), [&](const auto &other) {
            if (other.lower != pair.lower && other.lower != pair.upper &&
                other.upper != pair.lower && other.upper != pair.upper)
                return false;
            return !contact_bands_overlap(grids.at(other.lower), grids.at(other.upper), other.interval) &&
                    contact_bands_overlap(proposed(other.lower), proposed(other.upper), other.interval);
        });
        if (breaks_neighbor)
            continue;
        bool claimed = false;
        for (PrintObject *object : m_objects) {
            if (object != pair.lower && object != pair.upper) continue;
            const auto &bounds = proposed(object);
            const auto &old = *object->prepared_layer_schedule();
            bool changed = bounds != grids.at(object);
            auto schedule = changed ? object->schedule_from_layer_boundaries(bounds) : old;
            for (size_t i = 0; i < schedule.size(); ++i) {
                auto &layer = schedule[i];
                layer.model_contact_exclusion = old[i].model_contact_exclusion;
                const double sample = 0.5 * (bounds[2 * i] + bounds[2 * i + 1]);
                if ((!priority && !local_cut) || object != pair.lower || bounds[2 * i] < seam - EPSILON ||
                    sample >= pair.interval.roof_z) continue;
                // Nearby bottom faces may share one printable layer. Assign only
                // those that enclose this slice, preserving holes and exposed cap.
                Polygons cut;
                for (const auto &other : contacts)
                    if (other.lower == object && other.upper == pair.upper &&
                        other.interval.floor_z <= sample && sample < other.interval.roof_z)
                        polygons_append(cut, to_polygons(other.lower_exclusion));
                if (cut.empty()) continue;
                cut = intersection(cut, to_polygons(upper_coverage_at(*object, *pair.upper, sample,
                    [this] { this->throw_if_canceled(); })));
                if (cut.empty()) continue;
                if (layer.model_contact_exclusion) {
                    // Do not mix edge cleanup with a previous ownership decision.
                    const auto &prior = *layer.model_contact_exclusion;
                    if (diff_ex(cut, prior.area).empty()) continue;
                    if (local_cut || prior.edge_resolution_mm > 0.) return false;
                    polygons_append(cut, to_polygons(prior.area));
                }
                auto exclusion = std::make_shared<ModelContactExclusion>();
                exclusion->area = union_ex(cut);
                if (local_cut) exclusion->edge_resolution_mm = config().resolution.value;
                if (!exclusion->area.empty()) claimed = true;
                layer.model_contact_exclusion = std::move(exclusion);
                changed = true;
            }
            if (changed) replacements.emplace_back(object, std::move(schedule));
        }
        if (replacements.empty() || (deferred && !claimed)) continue;
        if (priority || local_cut) {
            // The local grid is feasible but only a complete model plan can
            // establish that its walls and fill are printable. Keep the input
            // of this one trial so the existing cap is an independent second
            // choice, even if the first trial fails during wall planning.
            ContactSchedules original;
            for (const auto &replacement : replacements)
                original.emplace_back(replacement.first, *replacement.first->prepared_layer_schedule());
            *retry_at_lower_cap = [this, original = std::move(original), witness = *conflict,
                                   local_cut, early = deferred != nullptr]() mutable {
                install_model_contact_schedules(std::move(original));
                // An early witness cannot stand in for a complete plate audit.
                // If no alternative grid exists, recheck the original layers once.
                if (local_cut) return true;
                return prepare_model_contact_schedules(&witness) || early;
            };
        }
        // Planning still holds references to live layers in the early case.
        // Only the caller outside the model build may invalidate those layers.
        if (deferred)
            *deferred = std::move(replacements);
        else
            install_model_contact_schedules(std::move(replacements));
        BOOST_LOG_TRIVIAL(info) << "[K3 model contact] lower=" << pair.lower->model_object()->id().id
            << " upper=" << pair.upper->model_object()->id().id << " floor=" << pair.interval.floor_z
            << " roof=" << pair.interval.roof_z << " seam=" << seam
            << " policy=" << (local_cut ? "aligned_cell" : priority ? "upper_floor" : "preserve_lower_cap");
        return true;
    }
    return false;
}

} // namespace Slic3r
