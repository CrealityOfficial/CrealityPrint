#include "MultiDiameterModel.hpp"
#include "MultiDiameterDiagnostics.hpp"
#include "ClipperUtils.hpp"
#include "BoundingBox.hpp"
#include "I18N.hpp"
#include "format.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <locale>
#include <map>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <boost/log/trivial.hpp>
#include <tbb/parallel_for.h>
#include <boost/nowide/fstream.hpp>
#include "nlohmann/json.hpp"

namespace Slic3r { namespace MultiDiameter { namespace ModelPlanning {

ExPolygons printable_model_pieces(ExPolygons pieces, double nozzle_diameter)
{
    const double minimum_area = minimum_recovery_area_mm2(nozzle_diameter);
    const float erosion = float(scale_(0.5 * nozzle_diameter));
    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [&](const ExPolygon &piece) {
        return piece.area() * SCALING_FACTOR * SCALING_FACTOR < minimum_area ||
               (erosion > 0.f && shrink_ex(ExPolygons {piece}, erosion).empty());
    }), pieces.end());
    return pieces;
}

ExPolygons printable_model_core(ExPolygons pieces, double nozzle_diameter)
{
    pieces = printable_model_pieces(std::move(pieces), nozzle_diameter);
    const float radius = float(scale_(0.5 * nozzle_diameter));
    if (pieces.empty() || radius <= 0.f) return pieces;
    ExPolygons core;
    for (const ExPolygon &piece : pieces)
        append(core, intersection_ex(opening_ex(ExPolygons {piece}, radius), ExPolygons {piece}));
    return printable_model_pieces(std::move(core), nozzle_diameter);
}

namespace {

PlanError recovery_error(PlanErrorCode code, const char *message)
{
    return PlanError {code, message};
}

double bottom_z(const LayerGrid &grid, size_t layer)
{
    return layer == 0 ? grid.bottom_z : grid.print_z[layer - 1];
}

LayerBand make_band(const LayerGrid &grid, size_t bottom, size_t top)
{
    const double z = bottom_z(grid, bottom);
    return {bottom, top, {z, grid.print_z[top], grid.print_z[top] - z}};
}

void unite(ExPolygons &destination, const ExPolygons &area)
{
    if (area.empty()) return;
    if (destination.empty()) { destination = area; return; }
    Polygons polygons = to_polygons(destination);
    append(polygons, to_polygons(area));
    destination = union_ex(polygons);
}

// Diagnostics keep the exact integer polygons. They never normalize, offset,
// repair or otherwise change the planning geometry or its acceptance criteria.
double diagnostic_area_mm2(const ExPolygons &area)
{
    double total = 0.;
    for (const ExPolygon &polygon : area) total += polygon.area();
    return total * SCALING_FACTOR * SCALING_FACTOR;
}

nlohmann::json diagnostic_geometry(const ExPolygons &area)
{
    nlohmann::json polygons = nlohmann::json::array();
    bool have_point = false;
    std::int64_t min_x = 0, min_y = 0, max_x = 0, max_y = 0;
    size_t point_count = 0;
    const auto ring = [&](const Polygon &polygon) {
        nlohmann::json points = nlohmann::json::array();
        for (const Point &point : polygon.points) {
            const auto x = static_cast<std::int64_t>(point.x());
            const auto y = static_cast<std::int64_t>(point.y());
            points.push_back(nlohmann::json::array({x, y}));
            if (!have_point) { min_x = max_x = x; min_y = max_y = y; have_point = true; }
            else { min_x = std::min(min_x, x); min_y = std::min(min_y, y);
                   max_x = std::max(max_x, x); max_y = std::max(max_y, y); }
            ++point_count;
        }
        return points;
    };
    for (const ExPolygon &polygon : area) {
        nlohmann::json item;
        item["contour"] = ring(polygon.contour);
        item["holes"] = nlohmann::json::array();
        for (const Polygon &hole : polygon.holes) item["holes"].push_back(ring(hole));
        polygons.push_back(std::move(item));
    }
    nlohmann::json result {
        {"polygons", std::move(polygons)}, {"polygon_count", area.size()},
        {"point_count", point_count}, {"area_mm2", diagnostic_area_mm2(area)}
    };
    result["bounds_coord"] = have_point ? nlohmann::json {
        {"min", nlohmann::json::array({min_x, min_y})},
        {"max", nlohmann::json::array({max_x, max_y})}
    } : nlohmann::json(nullptr);
    return result;
}

nlohmann::json diagnostic_patch(const ModelWallPatch &patch)
{
    return nlohmann::json {
        {"id", patch.id}, {"region", patch.region},
        {"bottom_layer", patch.band.bottom_layer}, {"top_layer", patch.band.top_layer},
        {"bottom_z_mm", patch.band.span.bottom_z}, {"top_z_mm", patch.band.span.top_z},
        {"height_mm", patch.band.span.height}, {"geometry", diagnostic_geometry(patch.area)}
    };
}

struct ResidualColumn {
    size_t region;
    size_t bottom;
    size_t top;
    ExPolygons area;
    ModelResidualKind kind;
    bool floating;
};

bool covered_by_wall(const ExPolygons &area, const ExPolygons &owner)
{
    return std::all_of(area.begin(), area.end(), [&](const ExPolygon &p) {
        return wall_remainder_already_assigned(p, {&owner});
    });
}

// Preserve exclusive wall segments and holes even when integer differences round.
void subtract_owned_wall(ExPolygons &wall, const ExPolygons &owners, const std::function<void()> &checkpoint)
{
    if (owners.empty() || wall.empty()) return;
    ExPolygons kept;
    for (const ExPolygon &part : wall) {
        checkpoint();
        const ExPolygons original{part};
        if (!fill_domains_share_interior(original, owners)) {
            kept.push_back(part);
        } else if (!wall_remainder_already_assigned(part, {&owners})) {
            ExPolygons cut = wall_difference(original, owners);
            if (valid_footprint(cut) && !fill_domains_share_interior(cut, owners) &&
                wall_remainder_already_assigned(part, {&owners, &cut}) &&
                covered_by_wall(cut, original)) {
                append(kept, std::move(cut));
            } else {
                kept.push_back(part);
            }
        }
    }
    wall = std::move(kept);
}

template<class Patches>
bool repair_folded_seed(const ModelWallPlan &source, const std::vector<ModelDisposition> &dispositions,
                        const Patches &patches, ModelWallPatch &patch, const std::function<void()> &checkpoint)
{
    const auto &region = source.regions[patch.region];
    if (patch.height_policy != ModelHeightPolicy::Normal || patch.recovery_index ||
        patch.band.bottom_layer > patch.band.top_layer || patch.band.top_layer >= source.grid.print_z.size() ||
        region.original.size() != source.grid.print_z.size() || region.nozzle.filament_id == invalid_tool ||
        region.nozzle.physical_nozzle_id == invalid_tool) return false;
    for (ExPolygon &part : patch.area) {
        if (part.is_valid() && part.area() > 0.) continue;
        auto hull = lattice_wall_fold(part, region.nozzle.diameter);
        if (!hull) return false;
        const BoundingBox bounds = get_extents(part);
        for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) {
            checkpoint();
            ExPolygons same_walls, blocked;
            const auto collect = [&](const ExPolygons &area, ExPolygons &nearby) {
                for (const ExPolygon &p : area)
                    if (&p != &part && bounds.overlap(get_extents(p)))
                        nearby.push_back(p);
            };
            bool preceding = true;
            for (const ModelWallPatch &wall : patches) {
                if (&wall == &patch) preceding = false;
                if (wall.band.bottom_layer > i || wall.band.top_layer < i) continue;
                // Only a previously validated wall of this same region may own the negative lobe.
                collect(wall.area, preceding && wall.region == patch.region ? same_walls : blocked);
            }
            for (size_t r = 0; r < source.regions.size(); ++r)
                if (r != patch.region) collect(source.regions[r].effective[i], blocked);
            for (const ModelDisposition &transfer : dispositions)
                if (transfer.kind == ModelDispositionKind::BandProjection && transfer.target_region != patch.region &&
                    transfer.band.bottom_layer <= i && i <= transfer.band.top_layer)
                    collect(transfer.area, blocked);
            if (!valid_footprint(blocked) || !wall_fold_is_owned(part, region.original[i], region.effective[i],
                                                                 same_walls, blocked)) return false;
        }
        // Preserve group order, the material assignment, and every other contour and hole.
        part = std::move(*hull);
    }
    return true;
}

// Only these fields are staged. Source geometry/configuration and already
// generated native paths are neither copied nor changed during recovery.
struct RecoveryState {
    const ModelWallPlan &source;
    const std::function<void()> &cancel;
    const std::vector<ExPolygons> *floating_reference;
    WallSeamRepair &seams;
    std::vector<ModelWallPatch> patches;
    std::vector<ModelRecoveryRecord> records;
    std::vector<ModelDisposition> dispositions;
    std::vector<std::vector<ExPolygons>> effective;
    std::vector<ExPolygons> occupied;
    // Indices survive vector growth during independent recovery. Only enabled
    // for objects with real wall residuals.
    std::vector<std::vector<size_t>> independent_walls;
    std::vector<BoundingBox> independent_bounds;
    std::vector<size_t> hard_prefix;
    std::vector<ResidualColumn> columns;
    // No-band runs are ordered by layer, but a configuration boundary can split a run.
    std::map<size_t, std::vector<size_t>> no_band_runs; // consecutive gaps per region
    // Original demands for the final audit, only when a folded component was removed.
    std::map<const ModelWallResidual *, ExPolygons> cleaned_orphans;
    PlanId next_id = 1;
    ValidationResult failure;
    using ProgressClock = std::chrono::steady_clock;
    const ProgressClock::time_point started = ProgressClock::now();
    ProgressClock::time_point phase_started = started;
    mutable ProgressClock::time_point last_progress = started;
    const char *phase = "copy_source";
    mutable size_t phase_index = 0;
    size_t phase_total = 0;

    RecoveryState(const ModelWallPlan &plan, const std::function<void()> &callback,
                  const std::vector<ExPolygons> *reference, WallSeamRepair &seam_repair) :
        source(plan), cancel(callback), floating_reference(reference), seams(seam_repair), patches(plan.wall_patches()),
        records(plan.recoveries), dispositions(plan.dispositions), occupied(plan.grid.print_z.size())
    {
        phase_total = plan.regions.size();
        log_progress("begin");
        effective.reserve(plan.regions.size());
        for (const auto &region : plan.regions) {
            next_item();
            effective.push_back(region.effective);
        }
    }

    void log_progress(const char *event) const
    {
        const auto now = ProgressClock::now();
        BOOST_LOG_TRIVIAL(warning) << "[K3 recovery] mode=" << (floating_reference ? "fill" : "wall")
            << " object=" << (source.regions.empty() ? source.evidence.object_id : source.regions.front().source.object_id)
            << " regions=" << source.regions.size() << " grid=" << occupied.size()
            << " seeds=" << source.wall_patches().size() << " explicit_orphans=" << columns.size()
            << " patches=" << patches.size() << " records=" << records.size()
            << " phase=" << phase << " event=" << event
            << " index=" << phase_index << " total=" << phase_total
            << " phase_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(now - phase_started).count()
            << " elapsed_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(now - started).count();
        last_progress = now;
    }

    void begin_phase(const char *name, size_t total)
    {
        log_progress("end");
        phase = name;
        phase_started = ProgressClock::now();
        phase_index = 0;
        phase_total = total;
        log_progress("begin");
    }

    void checkpoint() const
    {
        if (cancel) cancel();
        if (ProgressClock::now() - last_progress >= std::chrono::seconds(5))
            log_progress("progress");
    }

    void next_item() const
    {
        ++phase_index;
        checkpoint();
    }

    nlohmann::json seed_material_context(const ModelWallPatch &patch, const BoundingBox &bounds, size_t remaining_points) const
    {
        // Retain source polygons verbatim; clipping here could erase the exact folded edge.
        const auto local = [&](const ExPolygons &input) {
            ExPolygons selected;
            size_t omitted = 0;
            for (const auto &p : input) {
                if (!bounds.overlap(get_extents(p))) continue;
                const size_t points = count_points(p);
                if (points > remaining_points) { ++omitted; continue; }
                remaining_points -= points;
                selected.push_back(p);
            }
            auto geometry = diagnostic_geometry(selected);
            geometry["omitted_polygons"] = omitted;
            return geometry;
        };
        auto materials = nlohmann::json::array();
        for (size_t layer = patch.band.bottom_layer; layer < source.grid.print_z.size() && layer <= patch.band.top_layer; ++layer)
            for (size_t r = 0; r < source.regions.size(); ++r) {
                const auto &owner = source.regions[r];
                if (layer >= owner.original.size() || layer >= effective[r].size()) continue;
                auto raw = local(owner.original[layer]), settled = local(effective[r][layer]);
                if (raw["polygons"].empty() && settled["polygons"].empty() &&
                    raw["omitted_polygons"] == 0 && settled["omitted_polygons"] == 0 && r != patch.region) continue;
                materials.push_back({{"layer", layer}, {"region", r},
                    {"filament_1based", owner.nozzle.filament_id == invalid_tool ? nlohmann::json(nullptr) :
                        nlohmann::json(owner.nozzle.filament_id + 1)},
                    {"source", std::move(raw)}, {"effective", std::move(settled)}});
            }
        return materials;
    }

    PlanError invalid_seed(const ModelWallPatch &patch) const
    {
        const size_t index = size_t(&patch - patches.data());
        const auto *region = patch.region < source.regions.size() ? &source.regions[patch.region] : nullptr;
        PlanErrorCode code = PlanErrorCode::InvalidReference;
        const char *reason = "empty footprint";
        size_t component = invalid_index, hole = invalid_index, previous = invalid_index;
        if (patch.id == 0) {
            code = PlanErrorCode::InvalidIdentity;
            reason = "missing patch ID";
        } else if (const auto it = std::find_if(patches.begin(), patches.begin() + index,
                [&](const ModelWallPatch &other) { return other.id == patch.id; }); it != patches.begin() + index) {
            previous = size_t(it - patches.begin());
            code = PlanErrorCode::DuplicateId;
            reason = "duplicate patch ID";
        } else if (!region) {
            reason = "unknown material region";
        } else if (!patch.area.empty()) {
            for (size_t i = 0; i < patch.area.size(); ++i) {
                const auto &part = patch.area[i];
                if (!part.contour.is_valid()) reason = "outer contour has fewer than three vertices";
                else if (!part.contour.is_counter_clockwise()) reason = "clockwise outer contour";
                else {
                    const auto it = std::find_if(part.holes.begin(), part.holes.end(),
                        [](const Polygon &ring) { return !ring.is_valid() || ring.is_counter_clockwise(); });
                    if (it != part.holes.end()) {
                        hole = size_t(it - part.holes.begin());
                        reason = !it->is_valid() ? "hole has fewer than three vertices" :
                                 it->area() == 0. ? "zero-area hole" : "counterclockwise hole";
                    } else if (!std::isfinite(part.area()) || part.area() <= 0.)
                        reason = "non-positive or non-finite component area";
                    else continue;
                }
                component = i;
                break;
            }
        }
        const auto &band = patch.band;
        const auto object = region ? region->source.object_id : source.evidence.object_id;
        std::ostringstream message;
        message.imbue(std::locale::classic());
        message << "Invalid initial model wall: " << reason << ". object=" << object
                << " patch=" << patch.id << " index=" << index << " region=" << patch.region;
        if (region && region->nozzle.filament_id != invalid_tool) message << " filament=" << region->nozzle.filament_id + 1;
        message << " grid_layers=[" << band.bottom_layer << ',' << band.top_layer << "] band_z=["
                << band.span.bottom_z << ',' << band.span.top_z << ']';
        if (component != invalid_index) message << " component=" << component;
        if (hole != invalid_index) message << " hole=" << hole;
        if (previous != invalid_index) message << " previous_index=" << previous;
        PlanError result{code, message.str()};
        if (region) {
            result.region = region->source;
            if (region->nozzle.filament_id != invalid_tool) result.filament_id = region->nozzle.filament_id;
        }
        result.print_z = band.span.top_z;
        result.task_id = patch.id;
        BOOST_LOG_TRIVIAL(error) << "[K3 invalid wall seed] " << result.message;

        write_diagnostics("invalid-wall-seed", [&](std::ostream &out) {
            nlohmann::json report{{"reason", reason}, {"message", result.message}, {"object_id", object},
                {"patch_id", patch.id}, {"patch_index", index}, {"region", patch.region},
                {"filament_1based", result.filament_id ? nlohmann::json(*result.filament_id + 1) : nlohmann::json(nullptr)},
                {"bottom_layer", band.bottom_layer}, {"top_layer", band.top_layer},
                {"bottom_z_mm", band.span.bottom_z}, {"top_z_mm", band.span.top_z}, {"mm_per_xy_unit", SCALING_FACTOR}};
            if (previous != invalid_index) {
                report["previous_patch_index"] = previous;
                const auto &prior = patches[previous];
                auto item = diagnostic_patch(prior);
                const auto &nozzle = source.regions[prior.region].nozzle;
                item["filament_1based"] = nozzle.filament_id == invalid_tool ? nlohmann::json(nullptr) : nlohmann::json(nozzle.filament_id + 1);
                item["materials_at_component"] = seed_material_context(prior, get_extents(prior.area), 16384);
                report["previous_patch"] = std::move(item);
            }
            if (!patch.area.empty()) {
                BoundingBox bounds;
                if (component != invalid_index) {
                    const auto &part = patch.area[component];
                    report["component_index"] = component;
                    if (hole != invalid_index) report["hole_index"] = hole;
                    report["component"] = diagnostic_geometry({part});
                    bounds = get_extents(hole != invalid_index ? part.holes[hole] : part.contour);
                } else {
                    // An ID collision may refer to two different physical walls.
                    report["footprint"] = diagnostic_geometry(patch.area);
                    bounds = get_extents(patch.area);
                }
                report["materials_at_component"] = seed_material_context(patch, bounds, previous == invalid_index ? 32768 : 16384);
            }
            out << report.dump();
        }, true);
        return result;
    }

    PlanError ownership_failure(const ModelWallPatch &patch, size_t layer, const ExPolygons &outside,
                                const ExPolygons *checked_area = nullptr, const ExPolygons *prior_occupancy = nullptr) const
    {
        const auto &area = checked_area ? *checked_area : patch.area;
        const auto &prior = prior_occupancy ? *prior_occupancy : occupied[layer];
        ExPolygons overlap = intersection_ex(area, prior);
        if (overlap.empty()) overlap = intersection_ex(prior, area);
        const auto &region = source.regions[patch.region];
        std::ostringstream message;
        message.imbue(std::locale::classic());
        message << std::setprecision(std::numeric_limits<double>::max_digits10)
                << "Settled model patches overlap in physical occupancy."
                << " object=" << region.source.object_id << " region=" << patch.region
                << " patch=" << patch.id << " filament=" << region.nozzle.filament_id + 1
                << " grid_layer=" << layer << " grid_z=" << source.grid.print_z[layer]
                << " band_z=[" << patch.band.span.bottom_z << "," << patch.band.span.top_z << "]"
                << " outside_mm2=" << diagnostic_area_mm2(outside)
                << " overlap_mm2=" << diagnostic_area_mm2(overlap);
        PlanError result {PlanErrorCode::ObjectGeometryConflict, message.str()};
        result.region = region.source;
        result.filament_id = region.nozzle.filament_id;
        result.print_z = source.grid.print_z[layer];
        result.task_id = patch.id;
        BOOST_LOG_TRIVIAL(error) << "K3 model ownership: " << result.message;

        // Use only the existing model-fixture output destination. A diagnostic
        // write failure must not replace the original slicing failure.
        const char *mode = std::getenv("CREALITY_K3_EXECUTION_FIXTURE");
        const char *output = std::getenv("CREALITY_K3_EXECUTION_FIXTURE_OUTPUT");
        if (!mode || std::string(mode) != "model" || !output || !*output) return result;
        try {
            const size_t failed_index = size_t(&patch - patches.data());
            nlohmann::json report {
                {"schema_version", 1}, {"stage", "model_recovery_occupancy"},
                {"message", result.message}, {"object_id", region.source.object_id},
                {"region", patch.region}, {"filament_1based", region.nozzle.filament_id + 1},
                {"grid_layer_0based", layer}, {"grid_z_mm", source.grid.print_z[layer]},
                {"grid_bottom_z_mm", bottom_z(source.grid, layer)},
                {"failed_patch_index", failed_index}, {"failed_patch", diagnostic_patch(patch)},
                {"occupied", diagnostic_geometry(prior)}, {"checked_area", diagnostic_geometry(area)},
                {"outside", diagnostic_geometry(outside)}, {"overlap", diagnostic_geometry(overlap)}
            };
            report["precision"] = {
                {"SCALING_FACTOR", SCALING_FACTOR}, {"coordinate_storage_bits", sizeof(coord_t) * 8},
                {"coordinate_units", "integer; multiply by SCALING_FACTOR to obtain mm"},
                {"area_scale_to_mm2", SCALING_FACTOR * SCALING_FACTOR},
                {"double_max_digits10", std::numeric_limits<double>::max_digits10},
                {"EPSILON_mm", EPSILON}, {"boolean_safety_offset", "No"},
                {"model_relation_tolerance_coord", model_geometry_tolerance},
                {"model_relation_tolerance_mm", model_geometry_tolerance * SCALING_FACTOR},
                {"winding", "contour CCW; holes CW"}
            };
            report["regions"] = nlohmann::json::array();
            for (size_t r = 0; r < source.regions.size(); ++r) {
                const auto &owner = source.regions[r];
                nlohmann::json item {
                    {"region", r}, {"transfer_group", owner.transfer_group},
                    {"active", bool(owner.active[layer])},
                    {"effective", diagnostic_geometry(effective[r][layer])}
                };
                if (layer < owner.original.size()) item["original"] = diagnostic_geometry(owner.original[layer]);
                item["filament_1based"] = owner.nozzle.filament_id == invalid_tool ? nlohmann::json(nullptr) :
                    nlohmann::json(owner.nozzle.filament_id + 1);
                item["physical_nozzle_0based"] = owner.nozzle.physical_nozzle_id == invalid_tool ? nlohmann::json(nullptr) :
                    nlohmann::json(owner.nozzle.physical_nozzle_id);
                item["nozzle_diameter_mm"] = owner.nozzle.diameter;
                report["regions"].push_back(std::move(item));
            }
            report["patches_at_layer"] = nlohmann::json::array();
            report["prior_patch_summary"] = nlohmann::json::array();
            for (size_t index = 0; index < patches.size(); ++index) {
                const auto &candidate = patches[index];
                if (layer < candidate.band.bottom_layer || layer > candidate.band.top_layer) continue;
                nlohmann::json item = diagnostic_patch(candidate);
                item["index"] = index;
                item["relative_to_failure"] = index < failed_index ? "before" : index == failed_index ? "failed" : "after";
                report["patches_at_layer"].push_back(std::move(item));
                if (index < failed_index) {
                    const ExPolygons pair_overlap = intersection_ex(patch.area, candidate.area);
                    const ExPolygons prior_outside = diff_ex(candidate.area, effective[candidate.region][layer]);
                    report["prior_patch_summary"].push_back({
                        {"id", candidate.id}, {"region", candidate.region},
                        {"overlap_with_failed_mm2", diagnostic_area_mm2(pair_overlap)},
                        {"outside_owner_mm2", diagnostic_area_mm2(prior_outside)},
                        {"overlap_polygon_count", pair_overlap.size()}, {"outside_polygon_count", prior_outside.size()}
                    });
                }
            }
            const std::string path = std::string(output) + ".ownership.json";
            boost::nowide::ofstream file(path, std::ios::binary | std::ios::trunc);
            if (!file) throw std::runtime_error("Could not open ownership diagnostic file");
            file << report.dump(2) << '\n';
            file.flush();
            if (!file) throw std::runtime_error("Could not write ownership diagnostic file");
            BOOST_LOG_TRIVIAL(error) << "K3 model ownership diagnostic: " << path;
        } catch (const std::exception &error) {
            BOOST_LOG_TRIVIAL(error) << "K3 model ownership diagnostic write failed: " << error.what();
        } catch (...) {
            BOOST_LOG_TRIVIAL(error) << "K3 model ownership diagnostic write failed: unknown exception";
        }
        return result;
    }

    void rebuild_independent_index()
    {
        if (independent_walls.empty()) return;
        for (auto &cell : independent_walls) cell.clear();
        independent_bounds.assign(patches.size(), BoundingBox{});
        for (size_t index = 0; index < patches.size(); ++index) {
            checkpoint();
            const auto &wall = patches[index];
            for (size_t i = wall.band.bottom_layer; i <= wall.band.top_layer; ++i)
                independent_walls[i].push_back(index);
        }
    }

    bool domain(size_t region, size_t bottom, size_t top) const
    {
        if (bottom > top || top >= occupied.size() ||
            hard_prefix[top + 1] != hard_prefix[bottom + 1])
            return false;
        const auto &active = source.regions[region].active;
        for (size_t i = bottom; i <= top; ++i)
            if (!active[i]) return false;
        return true;
    }

    PlanId allocate_id()
    {
        if (next_id == std::numeric_limits<PlanId>::max()) {
            failure = recovery_error(PlanErrorCode::InvalidIdentity, "Residual recovery exhausted its patch ID range.");
            return 0;
        }
        return next_id++;
    }

    ModelWallPatch new_patch(size_t region, size_t bottom, size_t top, const ExPolygons &area,
                             ModelHeightPolicy policy, size_t record)
    {
        ModelWallPatch patch;
        patch.id = allocate_id();
        patch.region = region;
        patch.band = make_band(source.grid, bottom, top);
        patch.area = area;
        patch.height_policy = policy;
        patch.bed_contact = std::abs(patch.band.span.bottom_z) <= EPSILON;
        patch.recovery_index = record;
        return patch;
    }

    // A donor's settled volume is authoritative. Only the newly acquired
    // steps (and a new split contour) must occur in the material reference.
    ExPolygons clear_column(size_t region, size_t bottom, size_t top, ExPolygons area,
                             const ModelWallPatch *donor = nullptr, size_t check_from = invalid_index,
                             std::vector<bool> *claimed = nullptr)
    {
        if (!domain(region, bottom, top)) return {};
        for (size_t i = bottom; i <= top && !area.empty(); ++i) {
            checkpoint();
            const bool in_donor = donor && i >= donor->band.bottom_layer && i <= donor->band.top_layer;
            if (!in_donor || (check_from != invalid_index && i >= check_from))
                area = intersection_ex(area, effective[region][i]);
            if (in_donor)
                area = diff_ex(area, diff_ex(occupied[i], donor->area));
            else {
                ExPolygons free = diff_ex(area, occupied[i]);
                // No second boolean for the regular unoccupied column. Same
                // geometry with a different vertex start also takes this path.
                if (claimed && !area.empty() && !occupied[i].empty() && free != area &&
                    Slic3r::area(free) < Slic3r::area(area) &&
                    reclaim_independent_contact(region, i, area, free))
                    (*claimed)[i - bottom] = true;
                area = std::move(free);
            }
        }
        return printable_model_pieces(std::move(area), source.regions[region].nozzle.diameter);
    }

    // Records describe affected output, including both halves of a recut.
    // Rebinding is therefore against the old output volume, not just the
    // original residual span (which may touch only one half of that output).
    void rebind(const ModelWallPatch &old_patch, const std::vector<ModelWallPatch> &replacement)
    {
        for (auto &record : records) {
            checkpoint();
            auto &ids = record.result_patch_ids;
            if (std::find(ids.begin(), ids.end(), old_patch.id) == ids.end()) continue;
            ids.erase(std::remove(ids.begin(), ids.end(), old_patch.id), ids.end());
            for (const auto &patch : replacement) {
                if (patch.band.bottom_layer > old_patch.band.top_layer ||
                    patch.band.top_layer < old_patch.band.bottom_layer ||
                    !geometry_has_overlap(patch.area, record.area))
                    continue;
                if (std::find(ids.begin(), ids.end(), patch.id) == ids.end()) ids.push_back(patch.id);
            }
        }
    }

    void remove_duplicate_area(ExPolygons &wall, const ExPolygons &owners) const
    {
        subtract_owned_wall(wall, owners, [&] { checkpoint(); });
    }

    ExPolygons owned_contact(size_t owner, size_t other, size_t layer, const ExPolygons &contact) const
    {
        std::vector<const ModelDisposition *> transfers;
        for (const ModelDisposition &record : dispositions)
            if (record.band.bottom_layer <= layer && layer <= record.band.top_layer) transfers.push_back(&record);
        return exclusive_wall_contact(source, transfers, owner, other, layer, contact, [&] { checkpoint(); });
    }

    bool reclaim_independent_contact(size_t region, size_t layer, const ExPolygons &source_area, ExPolygons &free)
    {
        const BoundingBox bounds = get_extents(source_area);
        ExPolygons claims;
        for (size_t index : independent_walls[layer]) {
            checkpoint();
            const ModelWallPatch &owner = patches[index];
            if (owner.region == region || owner.recovery_index ||
                source.regions[region].nozzle.filament_id == source.regions[owner.region].nozzle.filament_id) continue;
            auto &box = independent_bounds[index];
            if (!box.defined) box = get_extents(owner.area);
            if (!bounds.overlap(box)) continue;
            const ExPolygons contact = intersection_ex(source_area, owner.area);
            if (contact.empty() || !valid_footprint(contact) ||
                !fill_domains_share_interior(source_area, owner.area)) continue;
            // A seed explicitly named by a previously published recovery
            // remains bound to that material, even without recovery_index.
            const bool bound = std::any_of(records.begin(), records.end(), [&](const ModelRecoveryRecord &r) {
                return std::find(r.result_patch_ids.begin(), r.result_patch_ids.end(), owner.id) != r.result_patch_ids.end();
            });
            if (bound) continue;
            ExPolygons correct = owned_contact(region, owner.region, layer, contact);
            if (correct.empty() || !covered_by_wall(correct, source_area) || !covered_by_wall(correct, owner.area))
                continue;
            const ExPolygons counter = owned_contact(owner.region, region, layer, contact);
            if (fill_domains_share_interior(correct, counter)) continue;
            append(claims, std::move(correct));
        }
        if (claims.empty()) return false;
        ExPolygons inputs = free;
        append(inputs, std::move(claims));
        ExPolygons proposed = union_ex(inputs);
        if (!valid_footprint(proposed) || !covered_by_wall(proposed, source_area) ||
            !covered_by_wall(proposed, inputs) || !covered_by_wall(inputs, proposed)) return false;
        free = std::move(proposed);
        return true;
    }

    static bool scheduled(const ModelRegionGeometry &region, const LayerBand &band)
    {
        return std::any_of(region.candidates.begin(), region.candidates.end(), [&](const LayerBand &candidate) {
            return candidate.bottom_layer == band.bottom_layer && candidate.top_layer == band.top_layer;
        });
    }

    using WallLayerEdits = std::map<size_t, std::map<size_t, ExPolygons>>;

    ValidationResult settle_seed_layer(size_t layer, WallLayerEdits &edits)
    {
        struct Cell { size_t index; BoundingBox bounds; ExPolygons area; };
        std::vector<Cell> cells;
        const auto add_cell = [&](size_t j) {
            const auto &patch = patches[j];
            cells.push_back({j, get_extents(patch.area), patch.area});
        };
        if (independent_walls.empty()) {
            for (size_t j = 0; j < patches.size(); ++j)
                if (patches[j].band.bottom_layer <= layer && layer <= patches[j].band.top_layer) add_cell(j);
        } else {
            cells.reserve(independent_walls[layer].size());
            for (size_t j : independent_walls[layer]) add_cell(j);
        }
        for (size_t j = 0; j < cells.size(); ++j) {
            Cell &cell = cells[j];
            const ModelWallPatch &wall = patches[cell.index];
            ExPolygons same;
            for (size_t k = 0; k < j && !cell.area.empty(); ++k) {
                checkpoint();
                Cell &prior = cells[k];
                if (prior.area.empty() || !prior.bounds.overlap(cell.bounds)) continue;
                const ModelWallPatch &previous = patches[prior.index];
                const auto &a = source.regions[wall.region], &b = source.regions[previous.region];
                const bool same_process = previous.region == wall.region ||
                    (a.source.object_id == b.source.object_id && a.nozzle.filament_id == b.nozzle.filament_id &&
                     a.nozzle.physical_nozzle_id == b.nozzle.physical_nozzle_id && a.nozzle.diameter == b.nozzle.diameter &&
                     a.nozzle.heights.minimum == b.nozzle.heights.minimum && a.nozzle.heights.maximum == b.nozzle.heights.maximum &&
                     a.config == b.config);
                if (same_process) {
                    if (wall.height_policy != previous.height_policy) continue;
                    if (wall.band.bottom_layer == previous.band.bottom_layer && wall.band.top_layer == previous.band.top_layer) {
                        // The native first-layer flow follows the physical bottom of the band.
                        const bool bed_contact = wall.band.bottom_layer == 0 && std::abs(source.grid.bottom_z) <= EPSILON;
                        if (wall.bed_contact != previous.bed_contact && wall.bed_contact == bed_contact)
                            remove_duplicate_area(prior.area, cell.area);
                        else
                            append(same, prior.area);
                        continue;
                    }
                    // Honor the region's chosen layer schedule. With no unique
                    // preference, keep an existing legal band only if it owns
                    // the complete duplicate in XY and throughout Z.
                    const bool prefer_here = scheduled(a, wall.band), prefer_prior = scheduled(b, previous.band);
                    auto contains = [](const ModelWallPatch &outer, const ModelWallPatch &inner) {
                        return outer.band.bottom_layer <= inner.band.bottom_layer && outer.band.top_layer >= inner.band.top_layer &&
                               covered_by_wall(inner.area, outer.area);
                    };
                    if (prefer_here != prefer_prior ? prefer_here : contains(wall, previous))
                        remove_duplicate_area(prior.area, cell.area);
                    else if (prefer_here != prefer_prior ? prefer_prior : contains(previous, wall))
                        append(same, prior.area);
                    continue;
                }
                if (!fill_domains_share_interior(cell.area, prior.area)) continue;
                const ExPolygons contact = intersection_ex(cell.area, prior.area);
                if (contact.empty() || !valid_footprint(contact)) continue;
                const auto here = owned_contact(wall.region, previous.region, layer, contact);
                const auto there = owned_contact(previous.region, wall.region, layer, contact);
                if (fill_domains_share_interior(here, there)) continue;
                if (covered_by_wall(here, cell.area)) remove_duplicate_area(prior.area, here);
                if (covered_by_wall(there, prior.area)) remove_duplicate_area(cell.area, there);
            }
            remove_duplicate_area(cell.area, same);
        }
        ExPolygons used;
        std::vector<const ExPolygons *> sources;
        double rounding = 0.;
        for (Cell &cell : cells) {
            checkpoint();
            const auto &patch = patches[cell.index];
            if (wall_occupancy_conflicts(cell.area, used, sources, source.regions[patch.region].nozzle.diameter, rounding))
                return ownership_failure(patch, layer, {}, &cell.area, &used);
            if (!cell.area.empty()) extend_occupancy(used, sources, cell.area);
        }
        occupied[layer] = std::move(used);
        for (Cell &cell : cells)
            if (cell.area != patches[cell.index].area)
                edits[cell.index].emplace(layer, std::move(cell.area));
        return std::nullopt;
    }

    ValidationResult settle_duplicate_seeds(const std::vector<unsigned char> &conflicts)
    {
        WallLayerEdits edits;
        for (size_t layer = 0; layer < conflicts.size(); ++layer)
            if (conflicts[layer])
                if (auto error = settle_seed_layer(layer, edits)) return error;
        if (edits.empty()) return std::nullopt;
        std::map<size_t, std::vector<ModelWallPatch>> replacements;
        for (const auto &edit : edits) {
            checkpoint();
            const auto &index = edit.first;
            const auto &layers = edit.second;
            auto &replacement = replacements[index];
            const auto &wall = patches[index];
            const auto area_at = [&](size_t layer) -> const ExPolygons & {
                const auto found = layers.find(layer);
                return found == layers.end() ? wall.area : found->second;
            };
            const auto same_area = [](const ExPolygons &a, const ExPolygons &b) {
                return a == b || (!a.empty() && !b.empty() && get_extents(a) == get_extents(b) &&
                    covered_by_wall(a, b) && covered_by_wall(b, a));
            };
            for (size_t layer = wall.band.bottom_layer; layer <= wall.band.top_layer;) {
                const size_t begin = layer++;
                const ExPolygons &area = area_at(begin);
                while (layer <= wall.band.top_layer && same_area(area_at(layer), area)) ++layer;
                if (area.empty()) continue;
                const auto band = make_band(source.grid, begin, layer - 1);
                ModelWallPatch part{replacement.empty() ? wall.id : allocate_id(), wall.region, band, area,
                                    wall.height_policy, wall.bed_contact && begin == wall.band.bottom_layer, wall.recovery_index};
                if (failure) return failure;
                if ((begin != wall.band.bottom_layer || layer - 1 != wall.band.top_layer) &&
                    (part.height_policy == ModelHeightPolicy::ResidualDiameter || validate_patch_height(source, part)))
                    return PlanError{PlanErrorCode::ObjectGeometryConflict,
                        "Resolving a duplicate wall would require an unsupported local layer height.",
                        source.regions[wall.region].source, source.regions[wall.region].nozzle.filament_id,
                        band.span.top_z, wall.id};
                replacement.push_back(std::move(part));
            }
        }
        // Record IDs refer to physical output; transferring a color is never
        // evidence of extrusion by the losing region.
        std::vector<ModelWallPatch> settled;
        settled.reserve(patches.size());
        for (size_t i = 0; i < patches.size(); ++i) {
            auto it = replacements.find(i);
            if (it == replacements.end())
                settled.push_back(std::move(patches[i]));
            else
                for (auto &part : it->second) settled.push_back(std::move(part));
        }
        std::map<PlanId, const ModelWallPatch *> changed_ids;
        for (const auto &edit : edits) changed_ids.emplace(patches[edit.first].id, &patches[edit.first]);
        for (auto &record : records) {
            if (std::none_of(record.result_patch_ids.begin(), record.result_patch_ids.end(),
                    [&](PlanId id) { return changed_ids.count(id) != 0; })) continue;
            std::vector<PlanId> bound;
            for (PlanId id : record.result_patch_ids) {
                const auto it = changed_ids.find(id);
                if (it == changed_ids.end()) {
                    bound.push_back(id);
                    continue;
                }
                const ModelWallPatch &old = *it->second;
                for (const auto &part : settled) {
                    checkpoint();
                    if (part.region != old.region || part.band.bottom_layer > old.band.top_layer ||
                        part.band.top_layer < old.band.bottom_layer) continue;
                    if (std::any_of(part.area.begin(), part.area.end(), [&](const ExPolygon &p) {
                            return has_positive_material_intersection(p, old.area, record.area);
                        })) bound.push_back(part.id);
                }
            }
            sort_remove_duplicates(bound);
            if (bound.empty()) return recovery_error(PlanErrorCode::ObjectGeometryConflict,
                "Duplicate wall resolution cannot bind the original material recovery.");
            record.result_patch_ids = std::move(bound);
        }
        BOOST_LOG_TRIVIAL(info) << "[K3 duplicate walls] corrected_patches=" << edits.size()
            << " fine_layers=" << std::count(conflicts.begin(), conflicts.end(), 1);
        patches = std::move(settled);
        rebuild_independent_index();
        return std::nullopt;
    }

    bool redundant_residual_fold(const ModelWallResidual &orphan, const ExPolygon &part) const
    {
        const auto &region = source.regions[orphan.region];
        if (independent_walls.empty() || orphan.floating || orphan.kind != ModelResidualKind::TooThin ||
            region.original.size() != occupied.size() || region.nozzle.filament_id == invalid_tool ||
            region.nozzle.physical_nozzle_id == invalid_tool || !std::isfinite(region.nozzle.diameter) ||
            region.nozzle.diameter <= 0. || part.area() != 0. || !part.holes.empty() || part.contour.size() < 4)
            return false;
        const BoundingBox box = get_extents(part);
        const int64_t width = int64_t(box.max.x()) - box.min.x(), height = int64_t(box.max.y()) - box.min.y();
        if (unscale_(std::max(width, height)) > region.nozzle.diameter) return false;

        for (size_t i = orphan.band.bottom_layer; i <= orphan.band.top_layer; ++i) {
            checkpoint();
            ExPolygons walls, projections;
            const auto collect = [&](ExPolygons &nearby, const ExPolygons &area) {
                for (const ExPolygon &p : area)
                    if (box.overlap(get_extents(p))) nearby.push_back(p);
            };
            for (size_t index : independent_walls[i])
                collect(walls, patches[index].area);
            // A projection can grant this material a wall in a layer without
            // local source paint. Other transfers are represented in effective.
            for (const ModelDisposition &transfer : dispositions)
                if (transfer.kind == ModelDispositionKind::BandProjection && transfer.target_region == orphan.region &&
                    transfer.band.bottom_layer <= i && i <= transfer.band.top_layer)
                    collect(projections, transfer.area);
            if (!covered_native_empty_wall_residual(part, walls, region.original[i], effective[orphan.region][i], projections))
                return false;
        }
        return true;
    }

    ValidationResult initialize(bool seeds_only = false)
    {
        begin_phase("initialize_grid", source.grid.hard_boundaries.size());
        checkpoint();
        if (auto error = validate_layer_grid(source.grid)) return error;
        const size_t count = occupied.size();
        if (floating_reference && floating_reference->size() != count)
            return recovery_error(PlanErrorCode::InvalidReference, "Floating-base reference does not match the source grid.");
        if (floating_reference)
            for (const auto &area : *floating_reference) {
                checkpoint();
                if (!valid_footprint(area))
                    return recovery_error(PlanErrorCode::InvalidReference, "Floating-base reference contains invalid geometry.");
            }
        std::vector<unsigned char> hard(count + 1, 0);
        for (const auto &boundary : source.grid.hard_boundaries) {
            next_item();
            if (std::abs(boundary.print_z - source.grid.bottom_z) <= EPSILON) hard[0] = 1;
            else {
                auto it = std::lower_bound(source.grid.print_z.begin(), source.grid.print_z.end(), boundary.print_z - EPSILON);
                if (it == source.grid.print_z.end() || std::abs(*it - boundary.print_z) > EPSILON)
                    return recovery_error(PlanErrorCode::InvalidGrid, "Recovery boundary does not identify a source-grid endpoint.");
                hard[size_t(it - source.grid.print_z.begin()) + 1] = 1;
            }
        }
        hard_prefix.resize(count + 2, 0);
        for (size_t i = 0; i <= count; ++i) hard_prefix[i + 1] = hard_prefix[i] + hard[i];
        begin_phase("initialize_regions", source.regions.size());
        for (size_t r = 0; r < source.regions.size(); ++r) {
            next_item();
            const auto &region = source.regions[r];
            if (region.active.size() != count || effective[r].size() != count)
                return recovery_error(PlanErrorCode::InvalidReference, "Recovery region does not cover the source grid.");
            bool used = false;
            for (size_t i = 0; i < count; ++i) {
                checkpoint();
                if (!valid_footprint(effective[r][i]) || (!effective[r][i].empty() && !region.active[i]))
                    return recovery_error(PlanErrorCode::InvalidReference, "Residual geometry has invalid or inactive ownership.");
                used |= !effective[r][i].empty();
            }
            if (used && (region.nozzle.filament_id == invalid_tool || region.nozzle.physical_nozzle_id == invalid_tool ||
                !std::isfinite(region.nozzle.diameter) || region.nozzle.diameter <= 0. ||
                !std::isfinite(region.nozzle.heights.minimum) || !std::isfinite(region.nozzle.heights.maximum) ||
                region.nozzle.heights.minimum <= 0. || region.nozzle.heights.maximum < region.nozzle.heights.minimum))
                return recovery_error(PlanErrorCode::InvalidNozzle, "A residual region needs its resolved normal nozzle window.");
        }
        std::unordered_set<PlanId> ids;
        std::vector<std::vector<const ExPolygons *>> seed_sources(count);
        std::vector<std::vector<size_t>> seeds_by_layer(floating_reference ? 0 : count);
        std::vector<double> rounding_mm2(count, 0.);
        std::vector<unsigned char> conflicts(count, false);
        const auto occupy_seed = [&](size_t layer, const ModelWallPatch &patch) {
            if (!conflicts[layer] && wall_occupancy_conflicts(patch.area, occupied[layer], seed_sources[layer],
                    source.regions[patch.region].nozzle.diameter, rounding_mm2[layer])) {
                conflicts[layer] = true;
                if (floating_reference) return;
            }
            extend_occupancy(occupied[layer], seed_sources[layer], patch.area);
        };
        begin_phase("initialize_seeds", patches.size());
        for (auto &patch : patches) {
            next_item();
            if (patch.id == 0 || !ids.insert(patch.id).second || patch.region >= effective.size() ||
                patch.area.empty() || (!valid_footprint(patch.area) && (floating_reference || !repair_folded_seed(source, dispositions, patches, patch, [&] { checkpoint(); }))))
                return invalid_seed(patch);
            if (auto error = validate_patch_height(source, patch)) return error;
            if (!domain(patch.region, patch.band.bottom_layer, patch.band.top_layer))
                return recovery_error(PlanErrorCode::HardBoundaryCrossed, "An existing patch crosses its active configuration domain.");
            for (size_t i = patch.band.bottom_layer; i <= patch.band.top_layer; ++i) {
                checkpoint();
                if (floating_reference) {
                    occupy_seed(i, patch);
                    if (conflicts[i]) return ownership_failure(patch, i, {});
                } else {
                    seeds_by_layer[i].push_back(size_t(&patch - patches.data()));
                }
            }
            if (patch.id == std::numeric_limits<PlanId>::max())
                return recovery_error(PlanErrorCode::InvalidIdentity, "Recovery has no free patch ID.");
            next_id = std::max(next_id, patch.id + 1);
        }
        if (!floating_reference) {
            // A layer owns its occupancy and rounding budget. Keep seed order
            // within the layer, after the serial pass has repaired folded seeds.
            tbb::parallel_for(size_t(0), count, [&](size_t layer) {
                for (size_t index : seeds_by_layer[layer]) {
                    if (cancel) cancel();
                    occupy_seed(layer, patches[index]);
                }
            });
            if (!seeds_only && !source.residuals.empty()) {
                independent_walls = std::move(seeds_by_layer);
                independent_bounds.resize(patches.size());
            }
        }
        if (std::find(conflicts.begin(), conflicts.end(), 1) != conflicts.end())
            if (auto error = settle_duplicate_seeds(conflicts)) return error;
        if (seeds_only) return std::nullopt;
        begin_phase("initialize_orphans", source.residuals.size());
        for (const ModelWallResidual &orphan : source.residuals) {
            next_item();
            if (orphan.region >= source.regions.size() || orphan.area.empty() ||
                !domain(orphan.region, orphan.band.bottom_layer, orphan.band.top_layer))
                return recovery_error(PlanErrorCode::InvalidReference, "An explicit model orphan has an invalid source domain.");
            if (auto error = validate_z_span(orphan.band.span)) return error;
            const LayerBand span = make_band(source.grid, orphan.band.bottom_layer, orphan.band.top_layer);
            if (std::abs(span.span.bottom_z - orphan.band.span.bottom_z) > EPSILON ||
                std::abs(span.span.top_z - orphan.band.span.top_z) > EPSILON ||
                std::abs(span.span.height - orphan.band.span.height) > EPSILON ||
                (orphan.kind != ModelResidualKind::NoBand && orphan.kind != ModelResidualKind::TooThin))
                return recovery_error(PlanErrorCode::InvalidBand, "An explicit model orphan does not match its recorded grid span.");
            const ExPolygons *area = &orphan.area;
            if (!valid_footprint(*area)) {
                ExPolygons &kept = cleaned_orphans[&orphan];
                for (const ExPolygon &part : orphan.area) {
                    if (valid_footprint({part})) kept.push_back(part);
                    else if (!redundant_residual_fold(orphan, part))
                        return recovery_error(PlanErrorCode::InvalidReference, "An explicit model orphan has an invalid source domain.");
                }
                area = &kept;
            }
            if (!area->empty())
                columns.push_back({orphan.region, orphan.band.bottom_layer, orphan.band.top_layer,
                                   *area, orphan.kind, orphan.floating});
        }
        begin_phase("sort_columns", columns.size());
        std::stable_sort(columns.begin(), columns.end(), [](const ResidualColumn &a, const ResidualColumn &b) {
            if (a.bottom != b.bottom) return a.bottom < b.bottom;
            if (a.top != b.top) return a.top < b.top;
            return a.region < b.region;
        });
        phase_index = columns.size();
        return std::nullopt;
    }

    ValidationResult check_no_band_gap(size_t index)
    {
        const ModelRecoveryRecord &current = records[index];
        auto &run = no_band_runs[current.region];
        if (!run.empty() && records[run.back()].source_band.top_layer + 1 != current.source_band.bottom_layer)
            run.clear();
        run.push_back(index);
        if (run.size() < 2) return std::nullopt;

        // A single sub-minimum tail can span several fine grid cells. Only a
        // continuous missing footprint tall enough for this nozzle is a gap.
        const auto &region = source.regions[current.region];
        const double top = current.source_band.span.top_z;
        const double minimum = region.nozzle.heights.minimum - EPSILON;
        if (top - records[run.front()].source_band.span.bottom_z < minimum)
            return std::nullopt;

        // Only complete islands still unoccupied after all local repairs count.
        // A sampled slope, a paint fringe or an island claimed by another tool
        // is not a lost model layer. Test the common printable footprint in XY.
        const auto lost_islands = [&](const ModelRecoveryRecord &gap) {
            ExPolygons islands;
            for (const ExPolygon &island : effective[gap.region][gap.source_band.top_layer]) {
                checkpoint();
                if (geometry_is_covered({island}, gap.area))
                    islands.push_back(island);
            }
            return islands;
        };
        ExPolygons missing = lost_islands(current);
        size_t first = run.size() - 1;
        while (first > 0) {
            const auto &earlier = records[run[--first]];
            missing = printable_model_pieces(intersection_ex(lost_islands(earlier), missing), region.nozzle.diameter);
            if (missing.empty()) return std::nullopt;
            if (top - earlier.source_band.span.bottom_z >= minimum) break;
        }
        const auto &previous = records[run[first]];
        const double bottom = previous.source_band.span.bottom_z;
        BOOST_LOG_TRIVIAL(warning) << "[K3 missing model layers] object=" << source.evidence.object_id
            << " region=" << current.region << " nozzle=" << region.nozzle.physical_nozzle_id
            << " layers=[" << previous.source_band.bottom_layer << ',' << current.source_band.top_layer << ']'
            << " z=[" << bottom << ',' << top << ']';
        return PlanError {PlanErrorCode::ObjectGeometryConflict,
            Slic3r::format(_u8L("Nozzle %d cannot print part of the model on consecutive layers between Z = %.3f mm and Z = %.3f mm. Change the layer height or nozzle and slice again."),
                           region.nozzle.physical_nozzle_id + 1, bottom, top),
            region.source, region.nozzle.filament_id, top};
    }

    ValidationResult suppress(ResidualColumn &column, ModelRecoveryKind kind)
    {
        if (column.area.empty()) return std::nullopt;
        // An orphan is an explicit planning decision, not a mutation of the
        // fine-layer reference. Void only its real, still unoccupied footprint.
        // Another material may already occupy part of the orphan's original run.
        size_t suppressed_cells = 0;
        double suppressed_area_mm2 = 0.;
        for (size_t i = column.bottom; i <= column.top; ++i) {
            checkpoint();
            ExPolygons area = intersection_ex(column.area, effective[column.region][i]);
            area = recovery_remainder(area, occupied[i]);
            if (wall_occupancy_conflicts(area, occupied[i])) {
                // A rounded difference may leave a narrow edge on a deposited wall.
                // Record only the clear remainder and account for every source point.
                for (float guard : {0.f, 1.f}) {
                    const ExPolygons clip = guard == 0.f ? occupied[i] : offset_ex(occupied[i], guard, jtSquare);
                    ExPolygons clear = recovery_remainder(area, clip);
                    if (!valid_footprint(clear) || wall_occupancy_conflicts(clear, occupied[i]) ||
                        !geometry_is_covered(clear, area)) continue;
                    ExPolygons accounted = occupied[i];
                    unite(accounted, clear);
                    if (!geometry_is_covered(area, accounted)) continue;
                    area = std::move(clear);
                    break;
                }
            }
            if (area.empty()) continue;
            ++suppressed_cells;
            suppressed_area_mm2 += diagnostic_area_mm2(area);
            const LayerBand span = make_band(source.grid, i, i);
            records.push_back({kind, column.region, span, area, {}});
            if (!floating_reference && column.kind == ModelResidualKind::NoBand && kind == ModelRecoveryKind::SuppressedUnresolved)
                if (auto error = check_no_band_gap(records.size() - 1)) return error;
            dispositions.push_back({ModelDispositionKind::Suppressed, column.region, invalid_index, span, std::move(area)});
        }
        BOOST_LOG_TRIVIAL(info) << "[K3 orphan suppression] object=" << source.evidence.object_id
            << " region=" << column.region << " source=" << (column.kind == ModelResidualKind::NoBand ? "no-band" : "too-thin")
            << " floating=" << column.floating << " layers=[" << column.bottom << ',' << column.top << ']'
            << " pending_area_mm2=" << diagnostic_area_mm2(column.area)
            << " suppressed_cells=" << suppressed_cells << " suppressed_cell_area_mm2=" << suppressed_area_mm2;
        column.area.clear();
        return std::nullopt;
    }

    ValidationResult independent(ResidualColumn &column)
    {
        if (column.area.empty() || column.floating) return std::nullopt;
        const auto &region = source.regions[column.region];
        LayerBandRequest request;
        request.nozzle = region.nozzle;
        request.bottom_layer = column.bottom;
        request.top_layer = column.top;
        request.source = region.source;
        request.bed_contact = std::abs(bottom_z(source.grid, column.bottom)) <= EPSILON;
        for (const auto &candidate : region.candidates)
            if (candidate.bottom_layer <= candidate.top_layer && candidate.top_layer < occupied.size())
                request.preferred_layer_count = std::max(request.preferred_layer_count,
                                                         candidate.top_layer - candidate.bottom_layer + 1);
        auto planned = plan_layer_bands(source.grid, request, cancel);
        if (const auto *error = std::get_if<PlanError>(&planned)) {
            if (error->code == PlanErrorCode::NoLegalBandCover) return std::nullopt;
            return *error;
        }
        std::vector<bool> claims;
        if (source.regions.size() > 1 && !independent_walls.empty()) claims.resize(column.top - column.bottom + 1, false);
        ExPolygons area = clear_column(column.region, column.bottom, column.top, column.area,
                                      nullptr, invalid_index, claims.empty() ? nullptr : &claims);
        if (area.empty()) return std::nullopt;
        // A cut at a later Z can round an edge across an earlier reservation.
        // Reconcile the common footprint before committing any of its bands.
        for (size_t layer = column.bottom; layer <= column.top; ++layer) {
            checkpoint();
            if ((claims.empty() || !claims[layer - column.bottom]) && wall_occupancy_conflicts(area, occupied[layer]))
                if (auto clear = trim_wall_seam(area, occupied[layer], &column.area))
                    area = std::move(*clear);
        }
        std::vector<unsigned char> conflicts;
        const size_t record_index = records.size();
        ModelRecoveryRecord record {ModelRecoveryKind::Independent, column.region,
                                    make_band(source.grid, column.bottom, column.top), area, {}};
        for (const auto &band : std::get<LayerBandPlan>(planned).bands) {
            checkpoint();
            ModelWallPatch patch = new_patch(column.region, band.bottom_layer, band.top_layer, area,
                                              ModelHeightPolicy::Normal, record_index);
            if (failure) return failure;
            for (size_t layer = band.bottom_layer; layer <= band.top_layer; ++layer) {
                checkpoint();
                if (!wall_occupancy_conflicts(patch.area, occupied[layer])) continue;
                const bool local_claim = !claims.empty() &&
                    std::any_of(claims.begin() + (band.bottom_layer - column.bottom),
                                claims.begin() + (band.top_layer - column.bottom + 1), [](bool v) { return v; });
                if (!local_claim && !floating_reference && seams.trim(source, column.region, band, patch.area, patches, occupied, cancel))
                    break; // The trimmed footprint cleared every cell of this band.
                if (floating_reference) {
                    patches.push_back(std::move(patch));
                    return ownership_failure(patches.back(), layer, {});
                }
                if (conflicts.empty()) conflicts.assign(occupied.size(), false);
                conflicts[layer] = true;
            }
            record.result_patch_ids.push_back(patch.id);
            patches.push_back(std::move(patch));
            const ModelWallPatch &added = patches.back();
            if (!independent_walls.empty()) independent_bounds.emplace_back();
            for (size_t layer = band.bottom_layer; layer <= band.top_layer; ++layer) {
                checkpoint();
                std::vector<const ExPolygons *> sources;
                if (!independent_walls.empty()) {
                    auto &on_layer = independent_walls[layer];
                    if (conflicts.empty() || !conflicts[layer]) {
                        sources.reserve(on_layer.size() + 1);
                        for (size_t j : on_layer) sources.push_back(&patches[j].area);
                    }
                    on_layer.push_back(patches.size() - 1);
                } else {
                    for (size_t j = 0; j + 1 < patches.size(); ++j)
                        if (patches[j].band.bottom_layer <= layer && layer <= patches[j].band.top_layer)
                            sources.push_back(&patches[j].area);
                }
                if (conflicts.empty() || !conflicts[layer])
                    extend_occupancy(occupied[layer], sources, added.area);
            }
        }
        records.push_back(std::move(record));
        if (!conflicts.empty())
            if (auto error = settle_duplicate_seeds(conflicts)) return error;
        column.area = diff_ex(column.area, area);
        return std::nullopt;
    }

    // A regular boundary may touch a vertex twice. Traversing the same
    // directed edge twice in one ring is a fold. Compare folds in either
    // direction since adjacent walls trace their shared edge oppositely.
    static std::vector<std::pair<Point, Point>> folded_edges(const ExPolygons &area)
    {
        std::vector<std::pair<Point, Point>> edges, folded;
        for (const ExPolygon &part : area)
            for (size_t i = 0; i < part.num_contours(); ++i) {
                const Points &ring = part.contour_or_hole(i).points;
                if (ring.empty()) continue;
                edges.clear();
                edges.reserve(ring.size());
                Point a = ring.back();
                for (const Point &b : ring) {
                    if (a != b) edges.emplace_back(a, b);
                    a = b;
                }
                std::sort(edges.begin(), edges.end());
                for (size_t j = 1; j < edges.size(); ++j)
                    if (edges[j] == edges[j - 1])
                        folded.emplace_back(std::minmax(edges[j].first, edges[j].second));
            }
        sort_remove_duplicates(folded);
        return folded;
    }

    static bool shares_fold(const ExPolygons &area, const ExPolygons &used)
    {
        if (area.empty() || used.empty()) return false;
        const auto incoming = folded_edges(area);
        if (!incoming.empty()) {
            const auto occupied = folded_edges(used);
            // Replaying coincident folds can multiply a short walk thousands
            // of times in the integer union. Refuse this proposed split while
            // the donor and the previously settled wall are still intact.
            for (const auto &edge : incoming)
                if (std::binary_search(occupied.begin(), occupied.end(), edge)) return true;
        }
        return false;
    }

    // Replay only the layers touched by the proposed split, in the same order
    // in which its old slot and appended patches would enter final occupancy.
    bool collect_split_occupancy(size_t index, size_t bottom, size_t top, size_t split,
                                 const ExPolygons &remainder, const ExPolygons &grown,
                                 std::vector<ExPolygons> &layers) const
    {
        layers.clear();
        layers.reserve(top - bottom + 1);
        for (size_t layer = bottom; layer <= top; ++layer) {
            checkpoint();
            ExPolygons used;
            std::vector<const ExPolygons *> contributors;
            // Match final wall validation, including rounding already used by
            // the unchanged prefix on this physical layer.
            double rounding_mm2 = 0.;
            const auto conflicts = [&](const ExPolygons &area, size_t region, bool changed) {
                return (changed && shares_fold(area, used)) ||
                    wall_occupancy_conflicts(area, used, contributors, source.regions[region].nozzle.diameter, rounding_mm2);
            };
            const bool grown_in_old_slot = remainder.empty() && (split == invalid_index || layer <= split);
            for (size_t j = 0; j < patches.size(); ++j) {
                const ModelWallPatch &patch = patches[j];
                const ExPolygons *area = &patch.area;
                if (j == index && grown_in_old_slot) {
                    area = &grown;
                } else {
                    if (layer < patch.band.bottom_layer || layer > patch.band.top_layer)
                        continue;
                    if (j == index) area = &remainder;
                }
                if (conflicts(*area, patch.region, j >= index)) return false;
                extend_occupancy(used, contributors, *area);
            }
            if (!grown_in_old_slot) {
                if (conflicts(grown, patches[index].region, true)) return false;
                extend_occupancy(used, contributors, grown);
            }
            layers.push_back(std::move(used));
        }
        return true;
    }

    bool prepare_split(size_t index, size_t bottom, size_t top, size_t split,
                       ExPolygons &grown, ExPolygons &remainder, std::vector<ExPolygons> &layers) const
    {
        const ExPolygons &donor = patches[index].area;
        remainder = recovery_remainder(donor, grown);
        if (valid_footprint(grown) && valid_footprint(remainder) &&
            collect_split_occupancy(index, bottom, top, split, remainder, grown, layers))
            return true;

        // At a nearly coincident interface, subtracting the new footprint from
        // its donor can create a separate island inside another settled wall.
        // Retain the donor's integer-grid boundary in the original band, and
        // try moving just the shared boundary one grid unit into the donor.
        const ExPolygons interior = offset_ex(donor, -1.f, jtRound, 0.25);
        if (interior.empty()) return false;
        ExPolygons adjusted;
        for (const ExPolygon &island : grown) {
            ExPolygons piece = intersection_ex(ExPolygons{island}, interior);
            // Keep an entire narrow island if no inset can represent it.
            if (piece.empty()) adjusted.push_back(island);
            else append(adjusted, std::move(piece));
        }
        // A representable change stays within the existing boundary tolerance
        // in both directions; a detached printable feature must remain covered.
        if (!valid_footprint(adjusted) || !geometry_is_covered(grown, adjusted) ||
            !geometry_is_covered(adjusted, grown))
            return false;
        ExPolygons remaining = recovery_remainder(donor, adjusted);
        if (!valid_footprint(remaining) ||
            !collect_split_occupancy(index, bottom, top, split, remaining, adjusted, layers))
            return false;
        grown = std::move(adjusted);
        remainder = std::move(remaining);
        return true;
    }

    void absorb(ResidualColumn &column, bool from_above, bool diameter)
    {
        if (column.floating) return;
        const auto &nozzle = source.regions[column.region].nozzle;
        const double ceiling = diameter ? nozzle.diameter : nozzle.heights.maximum;
        const size_t patch_count = patches.size();
        for (size_t index = 0; index < patch_count && !column.area.empty(); ++index) {
            checkpoint();
            const ModelWallPatch &donor = patches[index];
            if (donor.region != column.region || donor.area.empty()) continue;
            // The settled bed band keeps its original top and bottom.
            if (donor.bed_contact || std::abs(donor.band.span.bottom_z) <= EPSILON) continue;
            if (from_above ? donor.band.bottom_layer != column.top + 1 :
                             donor.band.top_layer + 1 != column.bottom)
                continue;
            const size_t bottom = from_above ? column.bottom : donor.band.bottom_layer;
            const size_t top = from_above ? donor.band.top_layer : column.top;
            const LayerBand combined = make_band(source.grid, bottom, top);
            if (combined.span.height < nozzle.heights.minimum - EPSILON || combined.span.height > ceiling + EPSILON ||
                (diameter && combined.span.height <= nozzle.heights.maximum + EPSILON))
                continue;
            ExPolygons area = clear_column(column.region, bottom, top,
                intersection_ex(column.area, donor.area), &donor);
            if (area.empty()) continue;
            ModelWallPatch unchanged = donor;
            std::vector<ExPolygons> layers;
            if (!prepare_split(index, bottom, top, invalid_index, area, unchanged.area, layers)) continue;
            ExPolygons remainder = diff_ex(column.area, area);
            if (geometry_is_covered(column.area, remainder)) continue;
            const size_t record_index = records.size();
            ModelWallPatch grown = new_patch(column.region, bottom, top, area,
                diameter ? ModelHeightPolicy::ResidualDiameter : ModelHeightPolicy::Normal, record_index);
            if (failure) return;
            std::vector<ModelWallPatch> replacement;
            if (!unchanged.area.empty()) replacement.push_back(unchanged);
            replacement.push_back(grown);
            rebind(donor, replacement);
            const ModelRecoveryKind kind = diameter ?
                (from_above ? ModelRecoveryKind::DiameterUp : ModelRecoveryKind::DiameterDown) :
                (from_above ? ModelRecoveryKind::AbsorbUp : ModelRecoveryKind::AbsorbDown);
            records.push_back({kind, column.region, make_band(source.grid, column.bottom, column.top), area, {grown.id}});
            if (unchanged.area.empty()) patches[index] = std::move(grown);
            else {
                patches[index] = std::move(unchanged);
                patches.push_back(std::move(grown));
            }
            // Publish each replacement layer together with its patches. The next
            // recovery must see the donor's new boundary on its old layers too.
            std::move(layers.begin(), layers.end(), occupied.begin() + bottom);
            column.area = std::move(remainder);
        }
    }

    void repartition(ResidualColumn &column)
    {
        if (column.floating) return;
        const auto &range = source.regions[column.region].nozzle.heights;
        const size_t patch_count = patches.size();
        for (size_t index = 0; index < patch_count && !column.area.empty(); ++index) {
            checkpoint();
            const ModelWallPatch &donor = patches[index];
            if (donor.region != column.region || donor.area.empty() || donor.bed_contact ||
                std::abs(donor.band.span.bottom_z) <= EPSILON || donor.height_policy != ModelHeightPolicy::Normal ||
                donor.band.top_layer + 1 != column.bottom || !domain(column.region, donor.band.bottom_layer, column.top))
                continue;
            size_t split = invalid_index;
            ExPolygons overlap, area, donor_remainder, remainder;
            std::vector<ExPolygons> layers;
            size_t empty_footprints = 0, rejected_splits = 0, no_progress = 0;
            // Prefer the highest feasible split. A lower split checks an additional
            // source contour, so it can leave a different seam on the same donor.
            for (size_t candidate = donor.band.top_layer + 1; candidate-- > donor.band.bottom_layer;) {
                checkpoint();
                const double lower = make_band(source.grid, donor.band.bottom_layer, candidate).span.height;
                const double upper = make_band(source.grid, candidate + 1, column.top).span.height;
                const bool legal_heights = lower >= range.minimum - EPSILON && lower <= range.maximum + EPSILON &&
                                           upper >= range.minimum - EPSILON && upper <= range.maximum + EPSILON;
                if (!legal_heights) continue;
                if (overlap.empty()) {
                    overlap = intersection_ex(column.area, donor.area);
                    if (overlap.empty()) break;
                }
                area = clear_column(column.region, donor.band.bottom_layer, column.top, overlap, &donor, candidate);
                if (area.empty()) {
                    ++empty_footprints;
                    continue;
                }
                if (!prepare_split(index, donor.band.bottom_layer, column.top, candidate, area, donor_remainder, layers)) {
                    ++rejected_splits;
                    continue;
                }
                remainder = diff_ex(column.area, area);
                if (geometry_is_covered(column.area, remainder)) {
                    ++no_progress;
                    continue;
                }
                split = candidate;
                break;
            }
            if (empty_footprints || rejected_splits || no_progress) {
                BOOST_LOG_TRIVIAL(debug) << "[K3 wall repartition] object=" << source.evidence.object_id
                    << " region=" << column.region << " donor=" << donor.id
                    << " residual_layers=[" << column.bottom << ',' << column.top << ']'
                    << " empty_footprints=" << empty_footprints << " rejected_splits=" << rejected_splits
                    << " no_progress=" << no_progress
                    << " selected_lower_layers=" << (split == invalid_index ? 0 : split - donor.band.bottom_layer + 1);
            }
            if (split == invalid_index) continue;
            ModelWallPatch unchanged = donor;
            unchanged.area = std::move(donor_remainder);
            const size_t record_index = records.size();
            ModelWallPatch lower = new_patch(column.region, donor.band.bottom_layer, split, area,
                                              ModelHeightPolicy::Normal, record_index);
            ModelWallPatch upper = new_patch(column.region, split + 1, column.top, area,
                                              ModelHeightPolicy::Normal, record_index);
            if (failure) return;
            std::vector<ModelWallPatch> replacement;
            if (!unchanged.area.empty()) replacement.push_back(unchanged);
            replacement.push_back(lower);
            replacement.push_back(upper);
            rebind(donor, replacement);
            records.push_back({ModelRecoveryKind::Repartition, column.region,
                make_band(source.grid, column.bottom, column.top), area, {lower.id, upper.id}});
            const size_t bottom = donor.band.bottom_layer;
            if (unchanged.area.empty()) patches[index] = std::move(lower);
            else {
                patches[index] = std::move(unchanged);
                patches.push_back(std::move(lower));
            }
            patches.push_back(std::move(upper));
            std::move(layers.begin(), layers.end(), occupied.begin() + bottom);
            column.area = std::move(remainder);
        }
    }

    ValidationResult finish() const
    {
        checkpoint();
        std::unordered_set<PlanId> ids;
        for (const auto &patch : patches)
            if (patch.id == 0 || !ids.insert(patch.id).second)
                return recovery_error(PlanErrorCode::DuplicateId, "Recovery produced duplicate patch identities.");
        for (const auto &record : records) {
            checkpoint();
            const bool suppressed = is_model_suppression(record.kind);
            if (suppressed != record.result_patch_ids.empty())
                return recovery_error(PlanErrorCode::InvalidReference, "Recovery provenance lost its final result binding.");
            for (PlanId id : record.result_patch_ids)
                if (!ids.count(id))
                    return recovery_error(PlanErrorCode::InvalidReference, "Recovery provenance references a removed patch.");
        }
        for (const auto &patch : patches) {
            checkpoint();
            if (patch.recovery_index && *patch.recovery_index >= records.size())
                return recovery_error(PlanErrorCode::InvalidReference, "A recovered patch references missing provenance.");
            if (patch.height_policy == ModelHeightPolicy::ResidualDiameter) {
                if (!patch.recovery_index)
                    return recovery_error(PlanErrorCode::InvalidHeight, "A diameter-height patch has no recovery provenance.");
                const auto &record = records[*patch.recovery_index];
                if ((record.kind != ModelRecoveryKind::DiameterUp && record.kind != ModelRecoveryKind::DiameterDown) ||
                    record.region != patch.region || !geometry_is_covered(patch.area, record.area) ||
                    std::find(record.result_patch_ids.begin(), record.result_patch_ids.end(), patch.id) == record.result_patch_ids.end())
                    return recovery_error(PlanErrorCode::InvalidHeight, "Diameter-height provenance does not justify this local patch.");
            }
        }
        for (const auto &column : columns)
            if (!column.area.empty())
                return recovery_error(PlanErrorCode::InvalidBand, "An explicit model orphan was neither recovered nor suppressed.");
        // Reconcile only explicit planning orphans. A normal sloped-wall
        // sampling fringe was never an orphan and does not enter this check.
        for (const ModelWallResidual &orphan : source.residuals) {
            const auto it = cleaned_orphans.find(&orphan);
            const auto &area = it == cleaned_orphans.end() ? orphan.area : it->second;
            for (size_t i = orphan.band.bottom_layer; i <= orphan.band.top_layer; ++i) {
                checkpoint();
                const ExPolygons required = intersection_ex(area, effective[orphan.region][i]);
                ExPolygons accounted = occupied[i];
                for (const ModelRecoveryRecord &record : records)
                    if (is_model_suppression(record.kind) && record.region == orphan.region &&
                        record.source_band.bottom_layer <= i && i <= record.source_band.top_layer)
                        unite(accounted, record.area);
                const ExPolygons missing = printable_model_core(diff_ex(required, accounted),
                    source.regions[orphan.region].nozzle.diameter);
                if (missing.empty()) continue;
                std::ostringstream message;
                message << "A printable explicit model orphan has no terminal disposition. object="
                    << source.evidence.object_id << " region=" << orphan.region << " grid_layer=" << i
                    << " source=" << (orphan.kind == ModelResidualKind::NoBand ? "no-band" : "too-thin")
                    << " band_z=[" << orphan.band.span.bottom_z << ',' << orphan.band.span.top_z << ']'
                    << " missing_mm2=" << diagnostic_area_mm2(missing);
                PlanError error {PlanErrorCode::ObjectGeometryConflict, message.str()};
                error.region = source.regions[orphan.region].source;
                error.filament_id = source.regions[orphan.region].nozzle.filament_id;
                error.print_z = source.grid.print_z[i];
                BOOST_LOG_TRIVIAL(error) << "[K3 orphan accounting] " << error.message;
                return error;
            }
        }
        // Physical occupancy, height and provenance are the final invariants.
        // Fine-layer sampling differences are not missing deposition tasks.
        return std::nullopt;
    }
};

} // namespace

// A foreign copy can be removed only where both the painted source and
// coordinated material agree, or a recorded transfer accounts for it.
ExPolygons exclusive_wall_contact(const ModelWallPlan &source, const std::vector<const ModelDisposition *> &transfers,
                                 size_t owner, size_t other, size_t layer, const ExPolygons &contact,
                                 const std::function<void()> &checkpoint)
{
    const auto &a = source.regions[owner], &b = source.regions[other];
    if (a.source.object_id != b.source.object_id ||
        a.original.size() != source.grid.print_z.size() || b.original.size() != source.grid.print_z.size()) return {};
    ExPolygons claim = intersection_ex(intersection_ex(contact, a.original[layer]), a.effective[layer]);
    claim = diff_ex(diff_ex(claim, b.original[layer]), b.effective[layer]);
    claim.erase(std::remove_if(claim.begin(), claim.end(), [&](const ExPolygon &p) {
        const ExPolygons part{p};
        return !covered_by_wall(part, a.original[layer]) || !covered_by_wall(part, a.effective[layer]) ||
               fill_domains_share_interior(part, b.original[layer]) || fill_domains_share_interior(part, b.effective[layer]);
    }), claim.end());
    ExPolygons reserved;
    for (const ModelDisposition *record : transfers) {
        checkpoint();
        const ModelDisposition &transfer = *record;
        const bool projection = transfer.kind == ModelDispositionKind::BandProjection;
        if (transfer.target_region >= source.regions.size() || transfer.source_region >= source.regions.size() ||
            transfer.source_region == transfer.target_region || (!projection && transfer.source_region != owner &&
            transfer.target_region != owner && transfer.target_region != other)) continue;
        if (!projection && transfer.kind != ModelDispositionKind::BandSampling &&
            transfer.kind != ModelDispositionKind::ThinTransfer) continue;
        if (transfer.source_region == owner || transfer.target_region == other ||
            (projection && transfer.target_region != owner)) {
            // A receiver also keeps its claim against a third region that
            // did not donate the material. Both directions must respect
            // that reservation, even where a projection has no local paint.
            if (projection) append(reserved, transfer.area);
            else append(reserved, intersection_ex(transfer.area, source.regions[transfer.target_region].effective[layer]));
            continue;
        }
        ExPolygons received = intersection_ex(contact, transfer.area);
        if (!projection) received = intersection_ex(received, a.effective[layer]);
        for (ExPolygon &p : received) {
            if (!wall_remainder_already_assigned(p, {&transfer.area}) ||
                (!projection && !wall_remainder_already_assigned(p, {&a.effective[layer]}))) continue;
            if (transfer.source_region != other &&
                (fill_domains_share_interior({p}, b.original[layer]) ||
                 fill_domains_share_interior({p}, b.effective[layer]))) continue;
            claim.push_back(std::move(p));
        }
    }
    if (!reserved.empty() && !claim.empty()) {
        subtract_owned_wall(claim, reserved, checkpoint);
        // The conservative cut keeps its input when integer clipping cannot
        // separate it. Such a piece is still contested, not an exclusive claim.
        const BoundingBox bounds = get_extents(reserved);
        claim.erase(std::remove_if(claim.begin(), claim.end(), [&](const ExPolygon &part) {
            return bounds.overlap(get_extents(part)) && fill_domains_share_interior({part}, reserved);
        }), claim.end());
    }
    // Integer clipping can round an intersection across an oblique edge of
    // the incoming contact, even when it is contained in the receiver's paint.
    if (claim != contact && !covered_by_wall(claim, contact))
        claim = ownership_intersection(claim, contact);
    return claim;
}

void settle_generated_wall_folds(const ModelWallPlan &plan, std::deque<ModelWallPatch> &walls, const std::function<void()> &cancel)
{
    for (ModelWallPatch &patch : walls) {
        cancel();
        if (!valid_footprint(patch.area))
            repair_folded_seed(plan, plan.dispositions, walls, patch, cancel);
    }
}

// Wall-only callers keep pending orphans and use the same seed resolver as
// full slicing. Their normal validation already identifies disputed occupancy.
ValidationResult settle_initial_wall_geometry(ModelWallPlan &plan, const std::function<void()> &cancel)
{
    auto failure = validate_model_geometry(plan, false, cancel);
    if (!failure) return failure;
    if (failure->code != PlanErrorCode::ObjectGeometryConflict) {
        // A wrong first-layer copy may be diagnosed before its overlap is visited.
        if (failure->code != PlanErrorCode::InvalidBand ||
            std::none_of(plan.wall_patches().begin(), plan.wall_patches().end(), [&](const ModelWallPatch &patch) {
                return patch.bed_contact != (patch.band.bottom_layer == 0 && std::abs(plan.grid.bottom_z) <= EPSILON);
            })) return failure;
    }
    WallSeamRepair seams;
    RecoveryState state(plan, cancel, nullptr, seams);
    if (auto error = state.initialize(true)) return error;
    if (cancel) cancel();
    ModelWallPlan corrected = plan;
    corrected.replace_wall_patches(std::move(state.patches));
    corrected.recoveries = std::move(state.records);
    if (auto error = validate_model_geometry(corrected, false, cancel)) return error;
    plan = std::move(corrected);
    return std::nullopt;
}

ValidationResult recover_model_residuals(ModelWallPlan &plan, const std::function<void()> &cancel,
                                         const std::vector<ExPolygons> *floating_base_reference)
{
    WallSeamRepair seams;
    return recover_model_residuals(plan, cancel, floating_base_reference, seams);
}

ValidationResult recover_model_residuals(ModelWallPlan &plan, const std::function<void()> &cancel,
    const std::vector<ExPolygons> *floating_base_reference, WallSeamRepair &seams)
{
    if (cancel) cancel();
    RecoveryState state(plan, cancel, floating_base_reference, seams);
    if (auto error = state.initialize()) return error;
    state.begin_phase("independent", state.columns.size());
    for (auto &column : state.columns) {
        state.next_item();
        if (auto error = state.independent(column)) return error;
    }
    // Complete all normal-window opportunities before any diameter exception.
    state.begin_phase("absorb_up", state.columns.size());
    for (auto &column : state.columns) {
        state.next_item();
        state.absorb(column, true, false);
        if (state.failure) return state.failure;
    }
    state.begin_phase("absorb_down", state.columns.size());
    for (auto &column : state.columns) {
        state.next_item();
        state.absorb(column, false, false);
        if (state.failure) return state.failure;
    }
    state.begin_phase("repartition", state.columns.size());
    for (auto &column : state.columns) {
        state.next_item();
        state.repartition(column);
        if (state.failure) return state.failure;
    }
    state.begin_phase("diameter_up", state.columns.size());
    for (auto &column : state.columns) {
        state.next_item();
        state.absorb(column, true, true);
        if (state.failure) return state.failure;
    }
    state.begin_phase("diameter_down", state.columns.size());
    for (auto &column : state.columns) {
        state.next_item();
        state.absorb(column, false, true);
        if (state.failure) return state.failure;
    }
    state.begin_phase("suppress_unresolved", state.columns.size());
    for (auto &column : state.columns) {
        state.next_item();
        const auto reason = column.floating ? ModelRecoveryKind::SuppressedFloatingBase : ModelRecoveryKind::SuppressedUnresolved;
        if (auto error = state.suppress(column, reason)) return error;
    }
    state.begin_phase("validate_result", state.effective.size() * state.occupied.size());
    if (auto error = state.finish()) return error;
    state.checkpoint();
    state.log_progress("complete");
    size_t recovered = 0, suppressed = 0;
    for (const ModelRecoveryRecord &record : state.records)
        if (is_model_suppression(record.kind)) ++suppressed; else ++recovered;
    BOOST_LOG_TRIVIAL(info) << "[K3 wall recovery result] object=" << plan.evidence.object_id
        << " explicit_orphans=" << plan.residuals.size() << " recovery_records=" << recovered
        << " suppression_records=" << suppressed << " final_patches=" << state.patches.size();
    // No cancellation point during publication: all expensive work above was
    // private, and the following ownership transfers leave one complete draft.
    plan.replace_wall_patches(std::move(state.patches));
    plan.recoveries = std::move(state.records);
    plan.dispositions = std::move(state.dispositions);
    plan.residuals.clear();
    plan.walls.clear();
    return std::nullopt;
}

}}} // namespace Slic3r::MultiDiameter::ModelPlanning
