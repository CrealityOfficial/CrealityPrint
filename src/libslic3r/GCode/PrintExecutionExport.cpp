#include "../GCode.hpp"
#include "../GCodeReader.hpp"
#include "../Exception.hpp"
#include "../Print.hpp"
#include "../MultiDiameterModel.hpp"
#include "../SupportMergePlan.hpp"
#include "../AdhesionPlan.hpp"
#include "../I18N.hpp"
#include "../format.hpp"
#include "PrintExecutionInput.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <boost/log/trivial.hpp>

namespace Slic3r {
namespace {

bool is_model_deposition(MultiDiameter::RegionRole role)
{
    using MultiDiameter::RegionRole;
    return role == RegionRole::Wall || role == RegionRole::SparseInfill ||
           role == RegionRole::SolidInfill || role == RegionRole::Bridge;
}

// Model path events are emitted in order against immutable export layers.
bool same_model_config(const MultiDiameter::ExecutionEvent &previous, const MultiDiameter::ExecutionEvent &current)
{
    using namespace MultiDiameter;
    if (!previous.layer || !current.layer || previous.layer->kind != ExecutionLayerKind::Model ||
        current.layer->kind != ExecutionLayerKind::Model || !previous.deposition || !current.deposition ||
        !previous.deposition->region || !current.deposition->region)
        return false;
    return previous.layer->object_id == current.layer->object_id &&
           previous.layer->instance_index == current.layer->instance_index &&
           previous.layer->layer_index == current.layer->layer_index &&
           previous.deposition->region->region_id == current.deposition->region->region_id &&
           previous.deposition->nozzle.filament_id == current.deposition->nozzle.filament_id &&
           previous.deposition->nozzle.physical_nozzle_id == current.deposition->nozzle.physical_nozzle_id &&
           previous.transaction_id == current.transaction_id;
}

bool is_support_deposition(MultiDiameter::RegionRole role)
{
    return role == MultiDiameter::RegionRole::SupportBase || role == MultiDiameter::RegionRole::SupportInterface;
}

// A tower can inherit the following print's cooling phase, even if its physical Z
// was lowered by compaction. Do not look through a change of tool, Z or a pause.
const MultiDiameter::ExecutionEvent *tower_cooling_source(const std::vector<MultiDiameter::ExecutionEvent> &events,
                                                          size_t index, size_t &run_end)
{
    using namespace MultiDiameter;
    const auto &tower = events[index];
    const auto &nozzle = tower.deposition->nozzle;
    run_end = std::max(run_end, index + 1);
    for (; run_end < events.size(); ++run_end) {
        const auto &next = events[run_end];
        if (!next.deposition || next.transaction_id != tower.transaction_id ||
            std::abs(next.print_z - tower.print_z) > EPSILON ||
            next.deposition->nozzle.filament_id != nozzle.filament_id ||
            next.deposition->nozzle.physical_nozzle_id != nozzle.physical_nozzle_id)
            break;
        const auto role = next.deposition->role;
        if (is_model_deposition(role) || is_support_deposition(role))
            return &next;
        if (role != RegionRole::Tower || next.deposition->bed_contact)
            break;
    }
    return nullptr;
}

bool entity_height_matches(const ExtrusionEntity &entity, double height)
{
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity))
        return std::isfinite(path->height) && std::abs(path->height - height) <= EPSILON;
    const ExtrusionPaths *paths = nullptr;
    if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) paths = &loop->paths;
    if (const auto *multi = dynamic_cast<const ExtrusionMultiPath *>(&entity)) paths = &multi->paths;
    return paths && !paths->empty() && std::all_of(paths->begin(), paths->end(), [height](const ExtrusionPath &path) {
        return std::isfinite(path.height) && std::abs(path.height - height) <= EPSILON;
    });
}

// Keep the start of each independent path as a travel marker. It must never
// become an eligible extrusion between two disconnected rows of a tower band.
void append_tower_wipe_path(std::vector<WipeTower::Extrusion> &lines, const ExtrusionPath &path,
                            unsigned filament, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        lines.emplace_back(unscale(path.polyline.points[i]).cast<float>(), i == 0 ? 0.f : path.width, filament);
}

} // namespace

ExPolygons MultiDiameter::ExecutionObjectBinding::floor_footprint(size_t layer_index, double bottom_z) const
{
    ExPolygons footprint = execution_layer_footprint(*export_object->layers()[layer_index]);
    // Union separately in support layer order. Only terminal deposited paths
    // can support this floor, never demand areas of a future band.
    for (const SupportLayer *layer : export_object->support_layers())
        if (std::abs(layer->print_z - bottom_z) <= EPSILON) {
            Polygons paths;
            append_execution_footprint(layer->support_fills, paths);
            append(footprint, union_ex(paths));
        }
    return union_ex(footprint);
}

std::string GCode::execution_toolchange_retract(size_t event_index, std::function<std::string(double)> &wipe_before_toolchange)
{
    using namespace MultiDiameter;
    const auto &input = *m_execution_input;
    const auto &events = input.plan.events;
    const auto &event = events[event_index];
    const auto &incoming = input.paths[event.deposition->path.index];
    const unsigned next_filament = event.deposition->nozzle.filament_id;
    if (m_execution_transactions_emitted.empty() || !m_writer.need_toolchange(next_filament) ||
        (incoming.tower_source && incoming.tower_source->lifecycle))
        return retract(true, false);

    size_t previous = event_index;
    while (previous > 0 && !events[previous - 1].deposition)
        --previous;
    if (previous == 0)
        return retract(true, false);
    const auto &previous_event = events[previous - 1];
    const auto &outgoing = input.paths[previous_event.deposition->path.index];
    const Vec2f world_origin = input.source_plate_origin.head<2>().cast<float>();
    if (outgoing.tower_source) {
        // Extend from the last deposited point while the nozzle is still at tower Z.
        // A pause, a layer macro or a previous lift can invalidate that position.
        if (outgoing.tower_source->lifecycle || previous != event_index || !m_last_pos_defined ||
            !m_writer.is_current_position_clear() || m_wipe.path.points.size() < 2 ||
            m_wipe.path.first_point() != last_pos() ||
            !is_approx(m_writer.get_position().z(), previous_event.deposition_z() + m_config.z_offset.value))
            return retract(true, false);

        const auto &points = outgoing.path.polyline.points;
        const auto &a = points.back();
        const auto &b = points[points.size() - 2];
        const Point offset = Point::new_scale(input.source_plate_origin.head<2>() - origin());
        if (!is_approx(m_wipe.path.points[0], Point(a + offset)) || !is_approx(m_wipe.path.points[1], Point(b + offset)))
            return retract(true, false);

        const unsigned old_filament = m_writer.extruder()->id();
        WipeTower::ToolChangeResult boundary{};
        const Vec2f tail = unscale(a).cast<float>();
        const Vec2f before_tail = unscale(b).cast<float>();
        // Include only the contiguous, already printed tower paths before this change.
        size_t first = previous - 1;
        while (first > 0 && events[first - 1].deposition) {
            const auto& deposition = *events[first - 1].deposition;
            const auto& binding = input.paths[deposition.path.index];
            const auto& following = input.paths[events[first].deposition->path.index];
            if (!binding.tower_source || binding.tower_source->lifecycle ||
                deposition.nozzle.filament_id != old_filament ||
                !is_approx(events[first - 1].deposition_z(), previous_event.deposition_z()) ||
                binding.path.last_point() != following.path.first_point())
                break;
            --first;
        }
        for (size_t i = first; i < previous; ++i) {
            const auto& path = input.paths[events[i].deposition->path.index].path;
            append_tower_wipe_path(boundary.extrusions, path, old_filament, path.polyline.points.size());
        }
        const size_t purge_begin = boundary.extrusions.size();
        if (incoming.tower_source) { // The new line supplies its exclusion point only.
            append_tower_wipe_path(boundary.extrusions, incoming.path, next_filament, 2);
            boundary.extrusions[purge_begin].pos = unscale(input.tower_entry(event)).cast<float>();
        }
        boundary.purge_extrusions = std::make_pair(purge_begin, boundary.extrusions.size());
        const double tower_z = previous_event.deposition_z() + m_config.z_offset.value;
        const auto extension = WipeTowerIntegration::tower_wipe_extension(*this, *m_curr_print, boundary, next_filament,
            {tail, before_tail}, tower_z, world_origin, 0.f);
        return retract(true, false, LiftType::NormalLift, extension ? &*extension : nullptr);
    }

    if (incoming.tower_source)
        wipe_before_toolchange = [this, event_index](double minimum_exit_z) {
            return execution_wipe_nozzle_on_tower(event_index, minimum_exit_z);
        };
    return retract(true, false);
}

std::string GCode::execution_wipe_nozzle_on_tower(size_t event_index, double minimum_exit_z)
{
    using namespace MultiDiameter;
    const auto &input = *m_execution_input;
    const auto &events = input.plan.events;
    const auto &incoming = input.paths[events[event_index].deposition->path.index];
    const Vec2f world_origin = input.source_plate_origin.head<2>().cast<float>();

    if (m_execution_first_purge_event && !m_execution_printed_tower_events.empty()) {
        // Each completed tower band is a contiguous group of paths in plate-local XY.
        // Its first straight can continue across a purge/structural path boundary.
        const auto &first = *events[*m_execution_first_purge_event].deposition;
        const PlanId purge_band = input.paths[first.path.index].tower_source->band_id;
        WipeTower::ToolChangeResult purge{};
        purge.is_tool_change = true;
        for (size_t i = *m_execution_first_purge_event; i < event_index; ++i) {
            if (!events[i].deposition)
                continue;
            const auto &deposition = *events[i].deposition;
            const auto &binding = input.paths[deposition.path.index];
            if (!binding.tower_source || binding.tower_source->band_id != purge_band || binding.tower_source->brim)
                break;
            append_tower_wipe_path(purge.extrusions, binding.path, deposition.nozzle.filament_id,
                                   binding.path.polyline.points.size());
        }

        purge.purge_extrusions = std::make_pair(size_t(0), purge.extrusions.size());

        WipeTower::ToolChangeResult surface{};
        for (size_t index : m_execution_printed_tower_events) {
            const auto &deposition = *events[index].deposition;
            const auto &path = input.paths[deposition.path.index].path;
            append_tower_wipe_path(surface.extrusions, path, deposition.nozzle.filament_id, path.polyline.points.size());
        }
        const double tower_z = events[m_execution_printed_tower_events.back()].deposition_z() + m_config.z_offset.value;
        const Point next_target = input.tower_entry(events[event_index]);
        const Vec2f purge_entry = unscale(next_target).cast<float>();
        return WipeTowerIntegration::wipe_nozzle_on_printed_tower(*this, *m_curr_print,
            {&surface}, &purge, tower_z, purge_entry, m_nominal_z, world_origin, 0.f, next_target, minimum_exit_z);
    }
    return {};
}

// Inspect only expanded scripts. An unqualified M104 before Tn belongs to the outgoing
// material, and a preheat wait alone does not establish the print target.
void GCode::track_execution_temperature(const std::string &script, unsigned filament, bool selected)
{
    const std::string tool = "T" + std::to_string(filament);
    GCodeReader reader;
    reader.parse_buffer(script, [&](GCodeReader &, const GCodeReader::GCodeLine &line) {
        const auto cmd = line.cmd();
        if (cmd.empty() || cmd == "G92" || cmd == "G0" || cmd == "G1" || cmd == "G90" || cmd == "G91" ||
            cmd == "M106" || cmd == "M107" || cmd == "M400" || cmd == "M204" || cmd == "M900" ||
            cmd == "SET_PRESSURE_ADVANCE" || cmd == "SET_VELOCITY_LIMIT")
            return;

        // A macro, another tool or an ambiguous heater command invalidates the previous target.
        m_execution_temperature.reset();
        if (cmd.size() > 1 && cmd[0] == 'T' && cmd[1] >= '0' && cmd[1] <= '9') {
            selected = cmd == tool;
        } else if (selected && (cmd == "M104" || cmd == "M109")) {
            float target, explicit_tool;
            if (line.has_value('S', target) && target > 0.f &&
                (!line.has('T') || (line.has_value('T', explicit_tool) && explicit_tool == float(filament))))
                m_execution_temperature = ExecutionTemperature{filament, get_physical_nozzle_index(m_config, filament), target};
        }
    });
}

// This consumes an already validated, immutable input in its declared order.
// It is deliberately not a layer planner or a replacement for the export
// pipeline: cooling, pressure processing and file publication remain shared.
LayerResult GCode::process_execution_event(const Print &print, size_t event_index, const ExportTransactionIndex &transactions)
{
    using namespace MultiDiameter;
    print.throw_if_canceled();
    if (m_execution_input == nullptr || event_index >= m_execution_input->plan.events.size())
        throw std::runtime_error("Missing prepared execution event");

    const PreparedExecutionInput &input = *m_execution_input;
    if (input.plan.cancelled)
        throw std::runtime_error("Prepared execution plan was cancelled");
    const ExecutionEvent &event = input.plan.events[event_index];
    if (event_index == 0) {
        m_execution_printed_tower_events.clear();
        m_execution_first_purge_event.reset();
        m_execution_tower_run_end = 0;
    }
    const auto &config = print.config();
    const bool tower_wipe_enabled = config.wipe_tower_wipe_before_nozzle_change.value &&
        config.enable_prime_tower.value && !config.single_extruder_multi_material.value &&
        !config.prime_tower_toolchange_at_start.value && input.has_model_plan() &&
        has_independent_nozzle_types(config);
    const auto fail = [&event](const char *message) {
        throw std::runtime_error("Execution event " + std::to_string(event.id) + ": " + message);
    };
    if (m_writer.extruder() == nullptr)
        fail("initial tool was not registered by export startup");

    const bool lowered_tower = event.deposition_z() < event.print_z - EPSILON;
    const auto compact_travel_z = [&] {
        const double hop = m_config.z_hop.get_at(m_writer.extruder()->id());
        return std::min(event.print_z + std::max(0.4, hop), m_config.printable_height.value) + m_config.z_offset.value;
    };
    const auto same_tower_visit = [&event](const ExecutionEvent &other) {
        return other.deposition && other.deposition->role == RegionRole::Tower &&
            other.transaction_id == event.transaction_id && other.print_z == event.print_z &&
            other.deposition_z() == event.deposition_z();
    };
    const bool starts_z_group = event_index == 0 ||
        std::abs(input.plan.events[event_index - 1].print_z - event.print_z) > EPSILON;
    const bool ends_z_group = event_index + 1 == input.plan.events.size() ||
        std::abs(input.plan.events[event_index + 1].print_z - event.print_z) > EPSILON;
    if (starts_z_group && event_index != 0)
        ++m_execution_display_layer;
    m_layer_index = int(m_execution_display_layer);

    LayerResult result;
    result.layer_id = m_execution_display_layer;
    result.cooling_buffer_flush = ends_z_group;
    result.gcode_store_pos = event_index;
    result.cooling_layer_end_z = float(event.print_z);
    std::string &gcode = result.gcode;
    const bool skirt_event = event.deposition && event.deposition->role == RegionRole::Adhesion &&
        event.layer && input.adhesion_plan && event.layer->layer_index < input.adhesion_plan->tasks.size() &&
        input.adhesion_plan->tasks[event.layer->layer_index].kind == AdhesionTaskKind::Skirt;
    const bool starts_transaction = event.transaction_id &&
        m_execution_transactions_emitted.count(*event.transaction_id) == 0;
    // Capture the change before set_extruder_new selects the incoming tool. Only its first
    // tower path must preserve the retraction and restart extra left by its previous visit.
    const bool changes_tool = starts_transaction && event.deposition &&
        m_writer.need_toolchange(event.deposition->nozzle.filament_id);
    const bool tower_after_change = changes_tool && event.deposition->role == RegionRole::Tower;
    bool layer_retracted = false;
    const auto retract_for_layer = [&](bool changes_z) {
        const unsigned filament = m_writer.extruder()->id();
        if (!layer_retracted && changes_z && m_config.retract_when_changing_layer.get_at(filament)) {
            const ZHopType hop = ZHopType(m_config.z_hop_types.get_at(filament));
            const LiftType lift = hop == ZHopType::zhtAuto ? LiftType::SpiralLift : to_lift_type(hop);
            object_end_gcode(gcode) += tower_after_change ? lift_for_retraction(false, lift, getLimitSpeed()) :
                                                          retract(false, false, lift);
            layer_retracted = true;
        }
    };
    const bool changes_object = m_execution_labeled_object && event.layer &&
        (print.get_object(ObjectID(event.layer->object_id)) != m_execution_labeled_object ||
         event.layer->instance_index != m_execution_labeled_instance);
    if (starts_z_group || starts_transaction || changes_object || event.kind != ExecutionEventKind::Extrusion ||
        skirt_event || (event.deposition && event.deposition->role == RegionRole::Tower)) {
        gcode += end_execution_object();
        if (!m_writer.is_object_end_str_empty()) {
            const bool special_move = starts_transaction || lowered_tower || event.kind == ExecutionEventKind::Pause;
            const bool layer_script = starts_z_group && input.has_model_plan() &&
                (!config.before_layer_change_gcode.value.empty() || !config.layer_change_gcode.value.empty());
            if (special_move) {
                gcode += retract(false, false);
                m_writer.add_object_end_labels(gcode);
            } else {
                // Ordinary travel needs the actual entry point for distance and
                // lift selection. A layer macro must run outside the object and
                // can discard its wipe path, so finish that boundary first.
                m_execution_object_tail.swap(gcode);
                if (layer_script) {
                    retract_for_layer(m_writer.will_move_z(event.print_z + config.z_offset.value));
                    m_writer.add_object_end_labels(m_execution_object_tail);
                }
            }
        }
    }
    if (starts_z_group) {
        gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change) + "\n";
        gcode += ";Z:" + std::to_string(event.print_z) + "\n";
        if (m_layer_count > 0)
            gcode += m_writer.update_progress(unsigned(m_execution_display_layer), m_layer_count);
        print.set_status(80, Slic3r::format(I18N::translate(L("Generating G-code: layer %1%")),
                                          std::to_string(m_execution_display_layer + 1)));
    }

    // Calibration paths can modify m_config while extruding. For normal model
    // paths only the config copies can be shared; writer and layer state still
    // advance on every event.
    const bool reuse_config = !starts_z_group && !starts_transaction && input.has_model_plan() &&
        print.calib_mode() == CalibMode::Calib_None && same_model_config(input.plan.events[event_index - 1], event);
    if (!reuse_config) {
        m_config.apply(print.config(), true);
        m_config.apply(print.default_object_config(), true);
        m_config.apply(print.default_region_config(), true);
    }
    m_layer = nullptr;
    m_object_layer_over_raft = false;
    m_execution_material_layer.reset();
    m_execution_force_z_after_macro = false;
    // Auto lift queries all objects at the execution Z, including tower visits
    // without a model layer. A different height always needs a fresh window.
    if (!m_execution_print_z || *m_execution_print_z != event.print_z)
        m_overhang_query.ready = false;
    m_execution_print_z = event.print_z;
    m_execution_bed_contact = event.deposition ? event.deposition->bed_contact : false;
    m_writer.set_is_first_layer(*m_execution_bed_contact);
    m_nominal_z = event.print_z + m_config.z_offset.value;
    m_last_layer_z = float(event.print_z);
    m_max_layer_z = std::max(m_max_layer_z, m_last_layer_z);

    const PrintObject *object = nullptr;
    const ExecutionObjectBinding *object_binding = event.layer ? input.find_object(event.layer->object_id) : nullptr;
    const bool support_event = event.deposition && is_support_deposition(event.deposition->role);
    const bool adhesion_event = event.deposition && event.deposition->role == RegionRole::Adhesion;
    if (event.deposition && (is_model_deposition(event.deposition->role) || support_event)) {
        if (!event.layer || event.layer->kind != (support_event ? ExecutionLayerKind::Support : ExecutionLayerKind::Model) ||
            (!support_event && !event.deposition->region) ||
            (support_event && (!object_binding || !object_binding->support_plan || event.deposition->region)))
            fail("object deposition requires its verified model region or support task");
        const PrintObject *source_object = print.get_object(ObjectID(event.layer->object_id));
        if (!source_object || (input.has_model_plan() && (!object_binding || !object_binding->export_object)))
            fail("model source or immutable export geometry is missing");
        object = object_binding ? object_binding->export_object.get() : source_object;
        if (event.layer->instance_index >= object->instances().size() ||
            event.layer->layer_index >= (support_event ? object->support_layers().size() : object->layers().size()))
            fail("object model/support layer binding is no longer valid");
        m_layer = support_event ? static_cast<const Layer *>(object->support_layers()[event.layer->layer_index]) :
                                  object->layers()[event.layer->layer_index];
        if ((!support_event && event.deposition->region->region_id >= m_layer->region_count()) ||
            std::abs(m_layer->print_z - event.print_z) > EPSILON)
            fail("object region or layer Z no longer matches the event");
        if (!reuse_config) {
            m_config.apply(object->config(), true);
            if (!support_event)
                m_config.apply(m_layer->get_region(int(event.deposition->region->region_id))->region().config(), true);
        }
        const Point &offset = object->instances()[event.layer->instance_index].shift;
        const std::pair<const PrintObject *, Point> object_copy(object, offset);
        if (m_last_obj_copy != object_copy)
            m_avoid_crossing_perimeters.use_external_mp_once();
        m_last_obj_copy = object_copy;
        set_origin(unscale(offset));
        if (m_config.reduce_crossing_wall && m_execution_avoid_layer != m_layer) {
            m_avoid_crossing_perimeters.init_layer(*m_layer);
            m_execution_avoid_layer = m_layer;
        }
        bool layer_was_prepared = false;
        for (size_t i = event_index; i > 0; --i) {
            const ExecutionEvent &previous = input.plan.events[i - 1];
            if (previous.deposition && previous.layer &&
                (is_model_deposition(previous.deposition->role) || is_support_deposition(previous.deposition->role))) {
                layer_was_prepared = previous.layer->kind == ExecutionLayerKind::Model &&
                    previous.layer->object_id == event.layer->object_id &&
                    previous.layer->layer_index == event.layer->layer_index &&
                    previous.layer->instance_index == event.layer->instance_index &&
                    (!input.has_model_plan() || std::abs(previous.deposition->span.bottom_z - event.deposition->span.bottom_z) <= EPSILON);
                break;
            }
        }
        if (support_event) {
            // Support uses its generated native path roles and Flow; it must not
            // inherit the previous model region's overhang estimator cache.
            m_extrusion_quality_estimator.prepare_for_support_geometry(object, ExPolygons{});
        } else if (!layer_was_prepared) {
            // The estimator advances its previous-layer cache on every call.
            // Returning from a tower at the same Z must not advance it twice.
            if (object_binding) {
                // The footprint at the actual band floor contains only terminal
                // native tasks. Fine-grid effective areas may still be future material.
                ExPolygons empty_support;
                const ExPolygons *support = &empty_support;
                if (event.deposition->span.bottom_z > EPSILON) {
                    const auto found = std::lower_bound(object->layers().begin(), object->layers().end(),
                        event.deposition->span.bottom_z - EPSILON,
                        [](const Layer *layer, double z) { return layer->print_z < z; });
                    if (found == object->layers().end() ||
                        std::abs((*found)->print_z - event.deposition->span.bottom_z) > EPSILON)
                        fail("model band floor has no export geometry layer");
                    const size_t floor_index = size_t(found - object->layers().begin());
                    const auto floor_key = std::make_pair(event.layer->object_id, floor_index);
                    auto cached = m_execution_support_footprints.find(floor_key);
                    if (cached == m_execution_support_footprints.end())
                        cached = m_execution_support_footprints.emplace(floor_key,
                            object_binding->floor_footprint(floor_index, event.deposition->span.bottom_z)).first;
                    support = &cached->second;
                }
                m_extrusion_quality_estimator.prepare_for_support_geometry(object, *support);
            } else {
                if (m_layer->lower_layer)
                    m_extrusion_quality_estimator.prepare_for_new_layer(object, m_layer->lower_layer);
                m_extrusion_quality_estimator.prepare_for_new_layer(object, m_layer);
            }
        }
        m_extrusion_quality_estimator.set_current_object(object);
    } else if (adhesion_event) {
        if (!input.adhesion_plan || !object_binding || !object_binding->export_object || !event.layer ||
            event.layer->kind != ExecutionLayerKind::Adhesion ||
            event.layer->layer_index >= input.adhesion_plan->tasks.size() ||
            event.layer->instance_index >= object_binding->instances.size())
            fail("adhesion requires its independent immutable task");
        const AdhesionTask &task = input.adhesion_plan->tasks[event.layer->layer_index];
        if (task.source_object_id != event.layer->object_id || task.instance_index != event.layer->instance_index)
            fail("adhesion task belongs to another placed instance");
        object = object_binding->export_object.get();
        m_config.apply(object->config(), true);
        const Point &offset = object_binding->instances[event.layer->instance_index].shift;
        set_origin(unscale(offset));
        m_last_obj_copy = {object, offset};
        // Skirt/brim do not have a model layer, seam context or cooling ordinal.
        // Native auxiliary extrusion supports a null m_layer.
        m_avoid_crossing_perimeters.disable_once();
        m_extrusion_quality_estimator.prepare_for_support_geometry(object, ExPolygons{});
        m_extrusion_quality_estimator.set_current_object(object);
    } else {
        // Tower and explicit moves are plate-local. No synthetic Layer is made.
        set_origin(print.get_plate_origin().head<2>());
        m_avoid_crossing_perimeters.disable_once();
    }

    if (starts_z_group && input.has_model_plan()) {
        // A plate layer is a group of equal execution Z values, not a count of
        // objects, instances, tools or support tasks. Run both templates once.
        DynamicConfig layer_config;
        layer_config.set_key_value("layer_num", new ConfigOptionInt(int(m_execution_display_layer)));
        layer_config.set_key_value("layer_z", new ConfigOptionFloat(event.print_z));
        layer_config.set_key_value("max_layer_z", new ConfigOptionFloat(m_max_layer_z));
        const auto emit_layer_template = [&](const char *name, const std::string &text) {
            if (text.empty()) return;
            const unsigned filament = m_writer.extruder()->id();
            const std::string script = placeholder_parser_process(name, text, filament, &layer_config);
            track_execution_temperature(script, filament, true);
            gcode += script;
            gcode += '\n';
            // Firmware macros may move without publishing coordinates. The next
            // native path restores its true start and deposition Z after travel.
            m_writer.set_current_position_clear(false);
            m_wipe.reset_path();
        };
        emit_layer_template("before_layer_change_gcode", print.config().before_layer_change_gcode.value);
        m_need_change_layer_lift_z = true;
        emit_layer_template("layer_change_gcode", print.config().layer_change_gcode.value);
        gcode += ";_SET_FAN_SPEED_CHANGING_LAYER\n";
    }

    // Match the ordinary object-config application for first-layer travel.
    std::vector<unsigned int> first_travel_acceleration;
    first_travel_acceleration.reserve(m_config.initial_layer_travel_acceleration.values.size());
    for (size_t i = 0; i < m_config.initial_layer_travel_acceleration.values.size(); ++i) {
        const auto &configured = m_config.initial_layer_travel_acceleration;
        first_travel_acceleration.push_back(!configured.is_nil(i) && configured.values[i] > 0. ?
            unsigned(std::floor(configured.values[i] + 0.5)) : 0);
    }
    m_writer.set_first_layer_travel_acceleration(first_travel_acceleration);

    // A macro can move inside firmware without exposing its coordinates in the
    // parsed script. Remember uncertainty before travel_to clears the flag.
    auto move_to_event = [&](const Point &target, ExtrusionRole role, const char *description) {
        const bool force_z = !m_writer.is_current_position_clear();
        if (!m_last_pos_defined)
            set_last_pos(gcode_to_point(m_writer.get_position().head<2>()));
        retract_for_layer(m_writer.will_move_z(m_nominal_z));
        gcode += travel_to(target, role, description, m_nominal_z, true, tower_after_change);
        gcode += m_writer.unlift(getLimitSpeed());
        gcode += m_writer.travel_to_z_exact(m_nominal_z, "execution event Z", getLimitSpeed(), force_z);
        m_need_change_layer_lift_z = false;
    };

    if (event.kind == ExecutionEventKind::Travel) {
        const auto move = std::find_if(input.moves.begin(), input.moves.end(),
            [&event](const ExecutionMoveBinding &binding) { return binding.event_id == event.id; });
        if (move == input.moves.end())
            fail("travel target is missing");
        move_to_event(Point::new_scale(move->target.x(), move->target.y()), erNone, "execution travel");
    } else if (event.kind == ExecutionEventKind::Pause) {
        // Before the first transaction the start macro owns XY. The writer's
        // default world origin can be far outside the selected plate. Never
        // travel to it or use it as a return point for a first-layer pause.
        const bool resume_xy = !m_execution_transactions_emitted.empty();
        if (resume_xy) {
            if (!m_last_pos_defined)
                set_last_pos(gcode_to_point(m_writer.get_position().head<2>()));
            move_to_event(m_last_pos, erNone, "execution pause position");
        } else {
            gcode += m_writer.travel_to_z_exact(m_nominal_z, "execution pause Z", getLimitSpeed(), true);
            m_writer.sync_lifted_to_nominal_z(m_nominal_z);
        }
        const Vec3d resume_position = m_writer.get_position();
        gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Pause_Print) + "\n";
        if (event.pause_index) {
            if (*event.pause_index >= input.source_custom_gcodes.gcodes.size())
                fail("pause no longer refers to the captured project control event");
            std::string message = input.source_custom_gcodes.gcodes[*event.pause_index].extra;
            std::replace(message.begin(), message.end(), '\r', ' ');
            std::replace(message.begin(), message.end(), '\n', ' ');
            gcode += ";K3_PAUSE index=" + std::to_string(*event.pause_index) + " message=" + message + "\n";
        }
        gcode += placeholder_parser_process("machine_pause_gcode", m_config.machine_pause_gcode,
                                            m_writer.extruder()->id()) + "\n";
        m_execution_temperature.reset();
        m_wipe.reset_path();
        m_writer.set_current_position_clear(false);

        // As in ordinary export, firmware resume must restore the active tool,
        // coordinate/E modes and extrusion state. Recover XYZ explicitly here:
        // the generic unknown-position travel is a toolchange return that moves
        // XY before Z, which would discard the configured clearance after pause.
        // Do not use retract()/travel_to(): they defer the lift to that XY move.
        const double limit_speed = getLimitSpeed();
        const double resume_hop = std::max(0., m_writer.config.z_hop.get_at(m_writer.extruder()->id()));
        const double clearance_z = std::max({resume_position.z(), m_writer.get_position().z(),
            double(m_max_layer_z) + m_config.z_offset.value}) + resume_hop;
        gcode += m_writer.retract();
        gcode += m_writer.reset_e();
        gcode += m_writer.travel_to_z_exact(clearance_z, "execution pause clearance", limit_speed, true);
        if (resume_xy)
            gcode += m_writer.travel_to_xy(resume_position.head<2>(), "execution pause return", limit_speed);
        gcode += m_writer.travel_to_z_exact(resume_position.z(), "execution pause Z", limit_speed);
        m_writer.sync_lifted_to_nominal_z(resume_position.z());
        if (resume_xy) {
            set_last_pos(gcode_to_point(resume_position.head<2>()));
        } else {
            m_last_pos_defined = false;
            m_writer.set_current_position_clear(false);
        }
        m_need_change_layer_lift_z = false;
        // Keep the real retraction for the next extrusion/toolchange to consume.
    } else if (event.kind == ExecutionEventKind::Extrusion) {
        if (!event.deposition)
            fail("extrusion metadata is missing");
        const ExecutionDeposition &deposition = *event.deposition;
        if ((!is_model_deposition(deposition.role) && !is_support_deposition(deposition.role) &&
             deposition.role != RegionRole::Tower && deposition.role != RegionRole::Adhesion) || deposition.path.index >= input.paths.size())
            fail("unsupported deposition or missing path binding");
        const ExecutionPathBinding &binding = input.paths[deposition.path.index];
        const auto *start = binding.tower_source ? input.tower_start(event.id) : nullptr;
        const ExtrusionEntity &entity = binding.entity ? *binding.entity : binding.path;
        const bool native_speed = binding.entity && binding.speed_mm_s == -1.;
        if (!entity_height_matches(entity, deposition.actual_height) ||
            !std::isfinite(binding.speed_mm_s) || (!native_speed && binding.speed_mm_s <= 0.) ||
            (binding.entity && ((int(binding.model_source.has_value()) + int(binding.support_source.has_value()) +
                int(binding.adhesion_source.has_value()) != 1) || !object_binding || !object_binding->model_plan ||
                !object_binding->export_object || (binding.support_source && !object_binding->support_plan) ||
                (binding.adhesion_source && !input.adhesion_plan))))
            fail("entity height, speed or source does not match the prepared input");

        if (binding.tower_source && (deposition.role != RegionRole::Tower || event.layer ||
            binding.entity || !input.tower_plan))
            fail("tower path requires an independent plate-local binding");

        if (m_execution_transactions_emitted.empty() && !event.transaction_id)
            fail("first extrusion requires an explicit startup transaction");
        // A nozzle's first bed-facing band can occur after other Z groups. Resolve each
        // path, including transitions to ordinary bands without a material change.
        const int temperature = filament_print_temperature(deposition.nozzle.filament_id, deposition.bed_contact);
        if (starts_transaction) {
            const auto binding = transactions.find(*event.transaction_id);
            if (binding == transactions.end() || !binding->second.output)
                fail("transaction topology or output binding is missing");
            const auto &topology = *binding->second.topology;
            const auto *output = binding->second.output;
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
            set_toolchange_target_object(object);
#endif
            gcode += ";K3_EXECUTION_TRANSACTION id=" + std::to_string(output->id) +
                " material=" + std::to_string(deposition.nozzle.filament_id) +
                " print_temp=" + std::to_string(temperature) +
                " finalized=" + std::to_string(output->finalized_budget) +
                " required_mm3=" + std::to_string(output->required_flush_volume) +
                " device_mm3=" + std::to_string(output->device_flush_volume) +
                " tower_total_mm3=" + std::to_string(output->tower_flush_volume) +
                " tower_purge_mm3=" + std::to_string(output->tower_purge_volume) +
                (output->tower_brim_volume > 0. ? " tower_brim_mm3=" + std::to_string(output->tower_brim_volume) : "") +
                " tower_credit_mm3=" + std::to_string(output->tower_flush_credit) +
                " initialization_3x90=" + std::to_string(topology.requires_initialization_flush) + "\n";
            BOOST_LOG_TRIVIAL(info) << "[K3 execution transaction] id=" << output->id
                << " finalized=" << output->finalized_budget
                << " material=" << deposition.nozzle.filament_id + 1
                << " physical_nozzle=" << deposition.nozzle.physical_nozzle_id
                << " required_mm3=" << output->required_flush_volume
                << " device_mm3=" << output->device_flush_volume
                << " tower_total_mm3=" << output->tower_flush_volume
                << " tower_purge_mm3=" << output->tower_purge_volume
                << " tower_brim_mm3=" << output->tower_brim_volume
                << " tower_credit_mm3=" << output->tower_flush_credit
                << " initialization_3x90=" << topology.requires_initialization_flush;
            // Startup already applied the travel retract. The writer preselects the first tool
            // even if the start script primed a different filament, so check the script as well.
            const bool initializing_primed_filament = m_execution_transactions_emitted.empty() &&
                topology.requires_initialization_flush && m_start_gcode_filament == topology.next_filament_id &&
                !m_writer.need_toolchange(deposition.nozzle.filament_id);
            const std::string toolchange = set_extruder_new(deposition.nozzle.filament_id, event.print_z,
                float(output->device_flush_volume), float(output->wipe_start.x()), float(output->wipe_start.y()),
                float(output->wipe_max.x()), float(output->wipe_max.y()), output->tool_change_pos.cast<float>(),
                false, true, &topology, 0.f, output->outer_wall_wipe_segments, output,
                TowerWipeState::None, tower_wipe_enabled ? std::optional<size_t>(event_index) : std::nullopt,
                {}, initializing_primed_filament);
            m_execution_temperature.reset();
            track_execution_temperature(toolchange, deposition.nozzle.filament_id, topology.actions.empty());
            gcode += toolchange;
            m_execution_transactions_emitted.insert(*event.transaction_id);
            m_execution_first_purge_event.reset();
        }
        if (m_writer.extruder() == nullptr || m_writer.extruder()->id() != deposition.nozzle.filament_id ||
            get_physical_nozzle_index(m_config, m_writer.extruder()->id()) != deposition.nozzle.physical_nozzle_id)
            fail("active material/nozzle does not match deposition");

        const ExecutionTemperature target{deposition.nozzle.filament_id, deposition.nozzle.physical_nozzle_id,
                                          float(temperature)};
        if (temperature > 0 && m_execution_temperature != target) {
            gcode += m_writer.set_temperature(temperature, false, deposition.nozzle.filament_id);
            m_execution_temperature = target;
        }
        if (!deposition.bed_contact && !m_second_layer_things_done) {
            const auto future_bed_contact = std::find_if(input.plan.events.begin() + event_index + 1,
                input.plan.events.end(), [](const ExecutionEvent &future) {
                    return future.deposition && future.deposition->bed_contact;
                });
            if (future_bed_contact == input.plan.events.end()) {
                const int bed_temperature = get_bed_temperature(int(deposition.nozzle.filament_id), false,
                                                                 m_config.curr_bed_type);
                gcode += m_writer.set_bed_temperature(bed_temperature);
                m_second_layer_things_done = true;
            }
        }
        const char *cross_section = deposition.cross_section == DepositionCrossSection::RoundBridge ? "round_bridge" :
            deposition.cross_section == DepositionCrossSection::ThinBridge ? "thin_bridge" : "ordinary";
        gcode += ";K3_EXECUTION_PATH id=" + std::to_string(event.id) +
            " path=" + std::to_string(deposition.path.index) +
            " object=" + (event.layer ? std::to_string(event.layer->object_id) : "none") +
            " instance=" + (event.layer ? std::to_string(event.layer->instance_index) : "none") +
            " source_patch=" + std::to_string(binding.model_source ? binding.model_source->patch_id : 0) +
            (binding.support_source ? " support_task=" + std::to_string(binding.support_source->task_id) : "") +
            (binding.adhesion_source ? " adhesion_task=" + std::to_string(binding.adhesion_source->task_id) : "") +
            (binding.tower_source ? " tower_band=" + std::to_string(binding.tower_source->band_id) +
                " tower_path=" + std::to_string(binding.tower_source->path_index) + (binding.tower_source->brim ? " tower_kind=brim" : "") : "") +
            (start ? " start_offset_mm=" + std::to_string(unscale<double>(start->origin.distance_to(start->entry))) +
                     " ironing_mm=" + std::to_string(2. * start->ironing_distance()) : "") +
            " region=" + (deposition.region ? std::to_string(deposition.region->region_id) : "none") +
            " material=" + std::to_string(deposition.nozzle.filament_id) +
            " nozzle=" + std::to_string(deposition.nozzle.physical_nozzle_id) +
            " bottom=" + std::to_string(deposition.span.bottom_z) +
            " top=" + std::to_string(deposition.span.top_z) +
            " height=" + std::to_string(deposition.actual_height) +
            " cross_section=" + cross_section + " geometric_mm3=" + std::to_string(execution_geometric_volume(entity)) + "\n";

        // Preview the same stage for a preceding tower, but only model/support
        // deposition may advance the counter used by first-N-layer speeds.
        const bool advances_material = object != nullptr && !adhesion_event;
        const ExecutionEvent *cooling_source = advances_material ? &event : nullptr;
        if (binding.tower_source && !deposition.bed_contact &&
            !binding.tower_source->lifecycle && !binding.tower_source->brim)
            cooling_source = tower_cooling_source(input.plan.events, event_index, m_execution_tower_run_end);

        const unsigned filament_id = deposition.nozzle.filament_id;
        const auto stage = m_execution_material_stages.find(filament_id);
        int material_layer = stage == m_execution_material_stages.end() ? -1 : stage->second.first;
        if (deposition.bed_contact)
            material_layer = 0;
        int cooling_layer = material_layer;
        if (cooling_source) {
            // A material first joining above the bed starts in normal mode (-1).
            const bool contact = cooling_source->deposition->bed_contact;
            auto next = stage == m_execution_material_stages.end() ?
                std::make_pair(contact ? 0 : -1, cooling_source->print_z) : stage->second;
            if (std::abs(next.second - cooling_source->print_z) > EPSILON) {
                if (next.first >= 0 && !contact)
                    ++next.first;
                next.second = cooling_source->print_z;
            }
            cooling_layer = contact ? 0 : next.first;
            if (advances_material) {
                if (stage == m_execution_material_stages.end())
                    m_execution_material_stages.emplace(filament_id, next);
                else
                    stage->second = next;
                material_layer = cooling_layer;
            }
        }
        m_execution_material_layer = material_layer;
        gcode += ";_K3_EXECUTION_SEGMENT " + std::to_string(filament_id) + " " +
            std::to_string(cooling_layer) + " " + (deposition.bed_contact ? "1\n" : "0\n");

        if (deposition.role == RegionRole::Tower)
            gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n";
        if (input.has_model_plan() && object != nullptr && !skirt_event) {
            // Model, its support and instance-owned brim share the original
            // object identity. Export shadow IDs are deliberately not used.
            const PrintObject *source_object = event.layer ? print.get_object(ObjectID(event.layer->object_id)) : nullptr;
            if (!source_object || event.layer->instance_index >= source_object->instances().size())
                fail("object-exclusion labels have no live placed instance");
            gcode += begin_execution_object(*source_object, event.layer->instance_index);
        }
        std::string path_gcode;
        if (binding.entity) {
            // Let native loop handling choose the seam before its first travel.
            // Pre-travelling to the stored first point would bias Nearest seams.
            if (!m_last_pos_defined)
                set_last_pos(gcode_to_point(m_writer.get_position().head<2>()));
            m_execution_force_z_after_macro = !m_writer.is_current_position_clear();
            const bool changes_z = m_writer.will_move_z(m_nominal_z);
            retract_for_layer(changes_z);
            m_need_change_layer_lift_z = changes_z || m_execution_force_z_after_macro;
            const bool wall_perimeter = binding.model_source && binding.model_source->kind == ModelPathKind::WallPerimeter;
            ExtrusionEntitiesPtr empty_neighbors;
            const ExtrusionEntitiesPtr *neighbors = &empty_neighbors;
            if (wall_perimeter) {
                const PlanId patch_id = binding.model_source->patch_id;
                const auto patch_key = std::make_pair(event.layer->object_id, patch_id);
                auto found = m_execution_perimeter_neighbors.find(patch_key);
                if (found == m_execution_perimeter_neighbors.end()) {
                    const auto wall = std::find_if(object_binding->model_plan->walls.begin(), object_binding->model_plan->walls.end(),
                        [patch_id](const ModelWallOutput &output) { return output.patch_id == patch_id; });
                    if (wall == object_binding->model_plan->walls.end())
                        fail("model wall has no perimeter neighbor source");
                    const auto carrier = std::find_if(object_binding->model_plan->walls.begin(), object_binding->model_plan->walls.end(),
                        [&wall](const ModelWallOutput &output) { return output.patch_id == wall->wall_carrier_patch_id; });
                    if (carrier == object_binding->model_plan->walls.end())
                        fail("model wall has no shared perimeter carrier");
                    std::vector<const ExtrusionEntity *> leaves;
                    collect_execution_entities(carrier->perimeters, leaves);
                    ExtrusionEntitiesPtr borrowed;
                    borrowed.reserve(leaves.size());
                    // The legacy neighbor API uses mutable pointer types but
                    // only reads as_polyline(); ownership stays in model_plan.
                    for (const ExtrusionEntity *leaf : leaves)
                        borrowed.push_back(const_cast<ExtrusionEntity *>(leaf));
                    found = m_execution_perimeter_neighbors.emplace(patch_key, std::move(borrowed)).first;
                }
                neighbors = &found->second;
                gcode += "; COOLING_NODE: " + std::to_string(entity.get_cooling_node()) + "\n";
            }
            const char *label = adhesion_event ? (entity.role() == erSkirt ? "skirt" : "brim") : support_event ?
                (deposition.role == RegionRole::SupportInterface ? "support interface" : "support material") :
                wall_perimeter ? "perimeter" :
                binding.model_source->kind == ModelPathKind::WallThinFill ? "gap fill" : "infill";
            const double speed = adhesion_event ?
                m_config.support_speed.get_at(deposition.nozzle.physical_nozzle_id) : binding.speed_mm_s;
            path_gcode = extrude_entity(entity, label, speed, *neighbors);
        } else {
            // Preserve the established manual fixture and independent tower route.
            const Point &entry = binding.path.first_point();
            if (lowered_tower) {
                m_nominal_z = event.deposition_z() + m_config.z_offset.value;
                const bool arrive = event_index == 0 || !same_tower_visit(input.plan.events[event_index - 1]) ||
                    !m_writer.is_current_position_clear() || !m_last_pos_defined;
                if (arrive || last_pos() != entry) {
                    // Keep low XY segments inside the checked tower hull. Enter from model
                    // clearance and use only vertical hops between paths within this visit.
                    if (!m_writer.is_current_position_clear()) m_wipe.reset_path();
                    if (!m_last_pos_defined) set_last_pos(gcode_to_point(m_writer.get_position().head<2>()));
                    LiftType lift = LiftType::NormalLift;
                    const bool retract_move = arrive || needs_retraction(Polyline{last_pos(), entry}, binding.path.role(), lift);
                    if (retract_move && !tower_after_change) gcode += retract(false, false, LiftType::NormalLift);
                    const double local_hop = retract_move ? m_writer.retraction_lift_height(m_nominal_z) : 0.;
                    const double travel_z = arrive ? std::max(m_writer.get_position().z(), compact_travel_z()) :
                        std::min(m_nominal_z + local_hop, m_config.printable_height.value + m_config.z_offset.value);
                    gcode += m_writer.travel_to_z_exact(travel_z, "compacted tower clearance", getLimitSpeed(), arrive);
                    m_writer.sync_lifted_to_nominal_z(travel_z);
                    gcode += m_writer.travel_to_xy(point_to_gcode(entry), "travel above compacted tower", getLimitSpeed());
                    set_last_pos(entry);
                    gcode += m_writer.travel_to_z_exact(m_nominal_z, "descend over compacted tower", getLimitSpeed(), arrive);
                    m_writer.sync_lifted_to_nominal_z(m_nominal_z);
                }
                m_avoid_crossing_perimeters.reset_once_modifiers();
                m_need_change_layer_lift_z = false;
            } else
                move_to_event(entry, binding.path.role(), "execution path start");
            if (!start || !start->ironing()) {
                path_gcode = extrude_path(binding.path,
                    deposition.role == RegionRole::Tower ? "execution tower" : "execution wall", binding.speed_mm_s);
            } else {
                // Iron only the already printed part of the clipped first straight.
                ExtrusionPath lead(erWipeTower, binding.path.mm3_per_mm, binding.path.width, binding.path.height);
                lead.polyline = Polyline{entry, start->tip};
                path_gcode = extrude_path(std::move(lead), "execution tower", binding.speed_mm_s);
                const auto dry_move = [&](const Point &point, double speed) {
                    path_gcode += m_writer.travel_to_xy(point_to_gcode(point), "tower start", speed);
                    set_last_pos(point);
                };
                path_gcode += ";K3_TOWER_IRONING_BEGIN\n";
                if (start->retract_mm > 0.) path_gcode += m_writer.retract_for_ironing(start->retract_mm);
                dry_move(entry, start->back_speed);
                dry_move(start->tip, start->return_speed);
                if (start->retract_mm > 0.) path_gcode += m_writer.unretract();
                path_gcode += ";K3_TOWER_IRONING_END\n";
                auto tail = binding.path;
                auto &points = tail.polyline.points;
                if (start->tip == points[1]) points.erase(points.begin());
                else points.front() = start->tip;
                if (points.size() >= 2)
                    path_gcode += extrude_path(std::move(tail), "execution tower", binding.speed_mm_s);
                if (m_wipe.enable) {
                    m_wipe.path = binding.path.polyline;
                    m_wipe.path.reverse();
                }
            }
        }
        if (path_gcode.empty()) {
            const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity);
            BOOST_LOG_TRIVIAL(error) << "[K3 execution empty output] event=" << event.id
                << " source=" << (binding.tower_source ? "tower" : binding.adhesion_source ? "adhesion" : binding.support_source ? "support" : binding.model_source ? "model" : "fixture")
                << " patch=" << (binding.model_source ? binding.model_source->patch_id : 0)
                << " support_task=" << (binding.support_source ? binding.support_source->task_id : 0)
                << " adhesion_task=" << (binding.adhesion_source ? binding.adhesion_source->task_id : 0)
                << " tower_band=" << (binding.tower_source ? binding.tower_source->band_id : 0)
                << " path=" << deposition.path.index << " role=" << int(entity.role())
                << " loop=" << bool(loop) << " length_mm=" << entity.length() * SCALING_FACTOR
                << " material=" << deposition.nozzle.filament_id + 1
                << " physical_nozzle=" << deposition.nozzle.physical_nozzle_id
                << " diameter=" << deposition.nozzle.diameter << " z=" << event.print_z
                << " height=" << deposition.actual_height << " bed_contact=" << deposition.bed_contact
                << " seam_gap_mm=" << m_config.seam_gap.get_abs_value(deposition.nozzle.diameter)
                << " loop_clipping=" << m_enable_loop_clipping
                << " scarf_type=" << int(m_config.seam_slope_type.value)
                << " scarf_conditional=" << m_config.seam_slope_conditional.value;
            fail("prepared extrusion produced no G-code");
        }
        gcode += path_gcode;
        m_last_deposition_temperature = target;
        if (tower_wipe_enabled && binding.tower_source) {
            if (!m_execution_printed_tower_events.empty() &&
                !is_approx(input.plan.events[m_execution_printed_tower_events.back()].deposition_z(), event.deposition_z()))
                m_execution_printed_tower_events.clear();
            if (!binding.tower_source->lifecycle) {
                m_execution_printed_tower_events.push_back(event_index);
                if (binding.tower_source->purge && !m_execution_first_purge_event)
                    m_execution_first_purge_event = event_index;
            }
        }
        if (deposition.nozzle.filament_id < m_remaining_extruder_segment_uses.size() &&
            m_remaining_extruder_segment_uses[deposition.nozzle.filament_id] > 0)
            --m_remaining_extruder_segment_uses[deposition.nozzle.filament_id];
        if (deposition.role == RegionRole::Tower) {
            if (m_pending_print_temperature_tool == deposition.nozzle.filament_id)
                m_pending_temperature_wait_on_tower = true;
            gcode += ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n";
            if (lowered_tower && (event_index + 1 == input.plan.events.size() ||
                !same_tower_visit(input.plan.events[event_index + 1]))) {
                gcode += retract(false, false);
                const double clearance = compact_travel_z();
                gcode += m_writer.travel_to_z_exact(clearance, "leave compacted tower vertically", getLimitSpeed(), true);
                m_writer.sync_lifted_to_nominal_z(clearance);
                m_wipe.reset_path();
            }
            // Like the native tower integration, re-enter objects through the
            // plate travel planner even when the next object is unchanged.
            m_avoid_crossing_perimeters.use_external_mp_once();
        }
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
        set_toolchange_source_object(object);
#endif
    } else {
        fail("unsupported event kind");
    }

    if (!m_writer.is_object_end_str_empty())
        fail("object end was not emitted at the next travel or extrusion");
    if (!m_execution_object_tail.empty()) {
        gcode.insert(0, m_execution_object_tail);
        m_execution_object_tail.clear();
    }
    print.throw_if_canceled();
    return result;
}

} // namespace Slic3r
