#ifndef slic3r_GUI_WipeTowerPreviewCache_hpp_
#define slic3r_GUI_WipeTowerPreviewCache_hpp_

#include "Jobs/Worker.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/WipeTowerPlacement.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>

namespace Slic3r::GUI {

// Only modifies the estimator snapshot. Actual purge amounts depend on elapsed print time.
inline bool reserve_idle_purge_volume(WipeTowerPreviewInput& input)
{
    // Idle-time purge is implemented by the native generator only.
    if (input.planning_route() != WipeTowerPolicy::Route::Native)
        return false;
    auto& cfg = input.config;
    bool timed_purge = false;
    auto& minimums = cfg.filament_minimal_purge_on_wipe_tower;
    if (minimums.values.empty())
        return false;
    for (unsigned int filament : input.physical_filament_ids) {
        if (filament == 0 || filament > cfg.filament_diameter.size())
            continue;
        const size_t tool = filament - 1;
        const double volume = cfg.filament_pre_flush_tower_volume.get_at(tool);
        if (cfg.filament_pre_flush_tower_time.get_at(tool) > 0. && volume > minimums.get_at(tool)) {
            minimums.values.resize(cfg.filament_diameter.size(), minimums.get_at(0));
            minimums.values[tool] = volume;
            timed_purge = true;
        }
    }
    return timed_purge;
}

// Match the XY projection of the merged body and brim used for dragging.
// Keep it tower-local so all poses can reuse the same worker result.
inline Polygon native_tower_outline(const WipeTowerPreview& preview)
{
    Points points = preview.tower_mesh.convex_hull().points;
    append(points, preview.brim_mesh.convex_hull().points);
    return Geometry::convex_hull(std::move(points));
}

// Requests and publication run on the UI thread. Jobs only read their input
// snapshot. Replacing a slot releases its interest in any queued older job.
class WipeTowerPreviewCache
{
public:
    enum class Use { Scene, Shell, Placement, Validation };

    struct Result {
        std::shared_ptr<const WipeTowerPreview> preview;
        bool ready = false;
        std::exception_ptr error;
        double estimate_ms = 0.;
        bool cache_hit = false;
    };

    explicit WipeTowerPreviewCache(Worker& worker) : m_worker(worker) {}

    Result request(int plate_index, ObjectID plate_id, Use use, WipeTowerPreviewInput input)
    {
        auto& slot = m_slots[{plate_index, use}];
        input.route = input.planning_route();
        if (input.route == WipeTowerPolicy::Route::Pending) {
            slot.reset();
            auto pending = std::make_shared<WipeTowerPreview>();
            pending->source = WipeTowerPreview::Source::Pending;
            return {pending, true, {}};
        }
        if (input.empty()) {
            slot.reset();
            static const auto empty = std::make_shared<const WipeTowerPreview>();
            return {empty, true, {}};
        }
        // Pose is applied to the local mesh by the consumer.
        input.config.wipe_tower_x.values = {0.};
        input.config.wipe_tower_y.values = {0.};
        input.config.wipe_tower_rotation_angle.value = 0.;

        // A previous mixed estimate may describe a different stack or mapped nozzle.
        const bool keep_display = input.route == WipeTowerPolicy::Route::Native && slot &&
            slot->plate_id == plate_id && slot->input.route == input.route;
        // Scene, placement and validation can share the exact same job. The
        // validator may have different effective filaments or layer heights.
        for (const auto& item : m_slots) {
            const auto& other = item.second;
            if (item.first.first == plate_index && other && other->plate_id == plate_id && other->matches(input)) {
                if (!other->result.ready && !other->result.preview && keep_display)
                    other->result.preview = slot->result.preview;
                slot = other;
                Result result = slot->result;
                result.cache_hit = result.ready && !result.error;
                return result;
            }
        }

        auto entry = std::make_shared<Entry>(Entry{plate_id, std::move(input), {}});
        if (keep_display)
            entry->result.preview = slot->result.preview; // Display only until ready.
        slot = entry;
        std::weak_ptr<Entry> target = entry;
        auto built = std::make_shared<Result>();
        const bool queued = queue_job(m_worker, [target, built](Job::Ctl& ctl) {
            if (auto current = target.lock(); current && !ctl.was_canceled()) {
                const auto start = std::chrono::steady_clock::now();
                auto preview = std::make_shared<WipeTowerPreview>(current->input.estimate());
                if (preview->source == WipeTowerPreview::Source::NativeEstimate && preview->estimated_hull.empty())
                    preview->estimated_hull = native_tower_outline(*preview);
                built->preview = std::move(preview);
                built->estimate_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                if (built->preview->tower_mesh.empty() && current->input.route != WipeTowerPolicy::Route::Mixed)
                    throw std::runtime_error("Failed to generate the wipe tower.");
            }
        }, [target, built](bool canceled, std::exception_ptr& error) {
            if (auto current = target.lock(); current && !canceled) {
                built->ready = true;
                built->error = error;
                current->result = std::move(*built);
                current->changed = true;
            }
            error = nullptr; // The validator reports a failed calculation on the UI thread.
        });
        if (!queued)
            entry->result = {nullptr, true, std::make_exception_ptr(std::runtime_error("Could not queue the wipe tower preview."))};
        return entry->result;
    }

    void clear() { m_slots.clear(); m_worker.cancel_all(); }
    bool take_changed()
    {
        bool changed = false;
        for (auto& slot : m_slots)
            if (slot.second)
                changed |= std::exchange(slot.second->changed, false);
        return changed;
    }

private:
    struct Entry {
        ObjectID plate_id;
        WipeTowerPreviewInput input;
        Result result;
        bool changed = false;

        bool matches(const WipeTowerPreviewInput& other) const
        {
            if (input.filaments_count != other.filaments_count || input.height != other.height ||
                input.layer_height != other.layer_height || input.physical_filament_ids != other.physical_filament_ids ||
                input.route != other.route || input.mixed_sublayer_groups != other.mixed_sublayer_groups)
                return false;
            if (input.route != WipeTowerPolicy::Route::Mixed)
                return input.config == other.config;
            // Applied PrintConfig may also have runtime retraction or motion overrides.
            // Compare only the mixed estimator's inputs.
            if (input.print_flow_ratio != other.print_flow_ratio || input.stack != other.stack ||
                input.confirmed_stack_change != other.confirmed_stack_change ||
                !(input.fill_transition == other.fill_transition))
                return false;
            for (const char* key : {"printer_variant", "printer_nozzle_types", "print_nozzle_types", "filament_nozzle_types",
                    "multi_nozzle_diameter_mode", "filament_diameter", "filament_map", "nozzle_diameter",
                    "min_layer_height", "max_layer_height", "filament_flow_ratio", "filament_adhesiveness_category",
                    "filament_ids", "filament_type", "filament_is_support", "filament_soluble", "prime_volume",
                    "filament_minimal_purge_on_wipe_tower", "single_extruder_multi_material_priming", "purge_in_prime_tower",
                    "flush_volumes_matrix", "flush_multiplier", "wipe_tower_filament", "wipe_tower_no_sparse_layers",
                    "enable_prime_tower", "prime_tower_width", "prime_tower_rib_wall", "prime_tower_enhance_type",
                    "wipe_tower_extra_flow", "wipe_tower_extra_spacing",
                    "prime_tower_corner_rib_length", "prime_tower_fillet_wall", "wipe_tower_cone_angle",
                    "prime_tower_brim_width"}) {
                const auto* a = input.config.option(key);
                const auto* b = other.config.option(key);
                if (a != b && (!a || !b || *a != *b)) return false;
            }
            return true;
        }
    };
    Worker& m_worker;
    std::map<std::pair<int, Use>, std::shared_ptr<Entry>> m_slots;
};

// The queued click holds only a weak reference. A new project, plate, edit
// or cancellation can revoke it before the UI event loop runs the command.
struct TowerMoveAction
{
    ObjectID model_id, plate_id;
    int input_version;
    std::shared_ptr<const WipeTowerRelocation> suggestion;
    std::string message;

    bool current(ObjectID model, ObjectID plate, int version) const
    {
        return suggestion && model_id == model && plate_id == plate && input_version == version;
    }

    bool apply(ObjectID model, ObjectID plate, int version, DynamicPrintConfig& project, DynamicPrintConfig& canvas,
               const std::function<void()>& snapshot)
    {
        const bool valid = current(model, plate, version);
        const auto move = std::exchange(suggestion, {});
        if (!valid || move->plate_index < 0) return false;
        const size_t index = size_t(move->plate_index);
        auto* xs = project.option<ConfigOptionFloats>("wipe_tower_x");
        auto* ys = project.option<ConfigOptionFloats>("wipe_tower_y");
        if (!xs || !ys || xs->values.empty() || xs->values.size() != ys->values.size() ||
            move->from != Vec2d(xs->get_at(index), ys->get_at(index)))
            return false;

        snapshot();
        ConfigOptionFloat x(move->to.x()), y(move->to.y());
        xs->set_at(&x, index, 0);
        ys->set_at(&y, index, 0);
        canvas.set_key_value("wipe_tower_x", xs->clone());
        canvas.set_key_value("wipe_tower_y", ys->clone());
        return true;
    }
};

// One-shot placement for a loaded project or a printer change.
// The UI owns the input snapshot and only publishes a result that still matches it.
class LoadedTowerPlacement
{
public:
    std::shared_ptr<const WipeTowerPreview> preview;
    Polygon bed;
    Polygons obstacles;
    bool allow_rotation = false;
    size_t model_obstacles = 0; // Only printer changes may relax model clearance.
    bool ready = false;
    std::optional<WipeTowerPose> pose;

    static void schedule(Worker& worker, const std::shared_ptr<LoadedTowerPlacement>& request,
                         std::optional<WipeTowerPreviewInput> placement_input, WipeTowerPose saved)
    {
        std::weak_ptr<LoadedTowerPlacement> target = request;
        auto result = std::make_shared<std::optional<WipeTowerPose>>();
        bool queued = queue_job(worker, [target, placement_input = std::move(placement_input), saved, result](Job::Ctl& ctl) {
            auto work = target.lock();
            if (!work || ctl.was_canceled())
                return;
            // Only foreign-project defaults opt into the mixed lane estimate.
            // The displayed hull remains the fallback on a tight plate.
            Polygon reserved = work->preview->estimated_hull;
            Polygon nominal;
            const bool mixed = work->preview->source == WipeTowerPreview::Source::MixedEstimate;
            const bool mixed_default = placement_input && mixed;
            if (mixed_default) {
                nominal = reserved;
                const Polygon lanes = MultiDiameter::mixed_tower_placement_hull(*placement_input);
                append(reserved.points, lanes.points);
                reserved = Geometry::convex_hull(std::move(reserved.points));
            } else if (placement_input) {
                nominal = native_tower_outline(placement_input->estimate());
                append(reserved.points, nominal.points);
                reserved = Geometry::convex_hull(std::move(reserved.points));
            }
            Polygon placed = reserved;
            placed.rotate(Geometry::deg2rad(saved.rotation_degrees));
            placed.translate(saved.anchor);
            if (!reserved.empty() && diff(placed, work->bed).empty() &&
                (!mixed || intersection(Polygons{placed}, work->obstacles).empty())) {
                *result = saved;
                return;
            }
            auto canceled = [&] { return ctl.was_canceled() || work.use_count() == 1; };
            if (canceled())
                return;
            *result = find_loaded_wipe_tower_pose(reserved, work->bed, work->obstacles, saved, work->allow_rotation, canceled);
            if (!*result && work->model_obstacles > 0 && !canceled()) {
                // Before falling back to a smaller nominal tower, try to fit
                // the displayed tower at the selected angle, keeping all exclusions.
                const Polygons exclusions(work->obstacles.begin() + work->model_obstacles, work->obstacles.end());
                const Polygon shown = work->preview->footprint(saved.rotation_degrees);
                if (auto pos = nearest_wipe_tower_position(shown, work->bed, exclusions, saved.anchor))
                    *result = WipeTowerPose{*pos, saved.rotation_degrees};
            }
            if (!*result && !nominal.empty() && !canceled())
                *result = find_loaded_wipe_tower_pose(nominal, work->bed, work->obstacles, saved,
                                                      mixed_default && work->allow_rotation, canceled);
        }, [target, result](bool canceled, std::exception_ptr& error) {
            if (auto work = target.lock()) {
                if (!canceled && !error)
                    work->pose = *result;
                work->ready = true;
            }
            error = nullptr;
        });
        if (!queued)
            request->ready = true;
    }
};

} // namespace Slic3r::GUI
#endif
