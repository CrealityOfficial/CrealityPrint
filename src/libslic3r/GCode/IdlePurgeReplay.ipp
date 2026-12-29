// Included in GCode.cpp inside namespace Slic3r. Keep the checkpoint private
// to the serial generator. None of the downstream filters is snapshotted.
struct IdlePurgeCheckpoint
{
    // Split the generator state by function. Do not copy a writer: its
    // extruders point into its config and its active tool points into a vector.
    static auto motion(GCode& g)
    {
        auto& w = g.m_writer;
        return std::tie(w.m_pos, w.m_is_current_pos_clear, w.m_lifted, w.m_to_lift, w.m_to_lift_type,
                        w.m_current_speed, w.m_last_acceleration, w.m_last_travel_acceleration,
                        w.m_last_dec, w.m_last_jerk, w.m_travel_acceleration, w.m_is_first_layer,
                        g.m_support_risk_departure_factor,
                        w.m_has_auto_travel_acceleration_override, w.m_auto_travel_acceleration_override,
                        w.m_suppress_auto_travel_acceleration, w.m_gcode_label_objects_start,
                        w.m_gcode_label_objects_end, w.m_last_bed_temperature, w.m_last_bed_temperature_reached);
    }
    static auto layer(GCode& g)
    {
        return std::tie(g.m_layer, g.m_layer_index, g.m_origin, g.m_last_pos, g.m_last_pos_defined,
                        g.m_last_obj_copy, g.m_nominal_z, g.m_last_layer_z, g.m_max_layer_z,
                        g.m_last_height, g.m_last_width, g.m_object_layer_over_raft,
                        g.m_last_extrusion_role, g.m_last_notgapfill_extrusion_role,
                        g.m_last_processor_extrusion_role, g.m_is_overhang_fan_on, g.m_is_supp_interface_fan_on
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
                        , g.m_last_mm3_per_mm
#endif
                        );
    }
    static auto tools(GCode& g)
    {
        return std::tie(g.m_toolchange_count, g.m_remaining_extruder_segment_uses, g.m_no_tower_idle_change,
                        g.m_no_wipe_tower_print_start_layer, g.m_no_wipe_tower_print_start_z,
                        g.m_skeleton_flush_line_width, g.m_skeleton_flush_slowdown_speed_active,
                        g.m_temperature, g.m_timelapse_warning_code,
                        g.m_support_traditional_timelapse, g.m_second_layer_things_done,
                        g.m_brim_done, g.m_skirt_done, g.m_skirt_group_done, g.m_zaa_expected_extruder_id
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
                        , g.m_toolchange_source_object, g.m_toolchange_target_object
#endif
                        );
    }
    static auto extrusion(Extruder& e)
    {
        // A shared nozzle initializes only the shared E / retract registers.
        if (e.m_share_extruder)
            return std::tie(e.m_share_E, e.m_share_retracted, e.m_share_restart_extra);
        return std::tie(e.m_E, e.m_retracted, e.m_restart_extra);
    }
    template<typename... T> static std::tuple<T...> copy(std::tuple<T&...> refs) { return refs; }

    template<class State> static void capture_extruders(GCode& g, State& s)
    {
        for (auto& e : g.m_writer.m_extruders) {
            s.extrusion.emplace_back(extrusion(e));
            s.absolute.push_back(e.m_absolute_E);
        }
    }
    template<class State> static bool extruders_match(GCode& g, const State& s)
    {
        auto& es = g.m_writer.m_extruders;
        if (es.size() != s.extrusion.size()) return false;
        for (size_t i = 0; i < es.size(); ++i)
            if (extrusion(es[i]) != s.extrusion[i])
                return false;
        return true;
    }
    // Matched retraction registers and relative E make each tool's cumulative
    // offset independent of the replayed moves. Bound the mass change without
    // canceling an increase on one tool against a decrease on another.
    template<class State> static double weight_shift_g(GCode& g, const State& start)
    {
        if (!g.m_smoothSpeedAcc->get_acceleration_limit_mess_enable())
            return 0.;
        double shift = 0.;
        const auto& es = g.m_writer.m_extruders;
        for (size_t i = 0; i < es.size(); ++i) {
            const auto& e = es[i];
            if (e.m_absolute_E == start.absolute[i])
                continue;
            const double factor = e.filament_crossection() * e.filament_density() / 1000.;
            if (!(factor > 0.) || !std::isfinite(factor))
                return std::numeric_limits<double>::infinity();
            // Leave a milligram of clearance per changed tool for roundoff.
            shift += std::abs(e.m_absolute_E - start.absolute[i]) * factor + 0.001;
        }
        return shift;
    }
    template<class State> static void restore_extruders(GCode& g, const State& s, const State& start)
    {
        auto& es = g.m_writer.m_extruders;
        for (size_t i = 0; i < es.size(); ++i) {
            auto& e = es[i];
            // Relative E and no cumulative extrusion placeholders are required.
            // Carry this pass's totals across a reused segment, including refunds.
            e.m_absolute_E = s.absolute[i] + (e.m_absolute_E - start.absolute[i]);
            extrusion(e) = s.extrusion[i];
            if (e.id() == s.active) g.m_writer.m_extruder = &e;
        }
        // Direct tool selection bypasses the normal refresh. Update limits
        // before restoring the emitted acceleration and jerk registers.
        g.m_writer.update_nozzle_machine_limits();
    }
    static bool history_matches(const NoWipeTowerPrintStartHistory& a, const NoWipeTowerPrintStartHistory& b)
    {
        return a.m_initialized == b.m_initialized && a.m_layer_index == b.m_layer_index &&
               a.m_entries.size() == b.m_entries.size() &&
               std::equal(a.m_entries.begin(), a.m_entries.end(), b.m_entries.begin(),
                   [](const auto& l, const auto& r) { return l.layer_index == r.layer_index && l.world_mm == r.world_mm; });
    }
    static bool at_boundary(GCode& g, bool in_region = false)
    {
        return g.m_writer.extruder() && g.m_last_pos_defined &&
               !g.m_model_time_flush && !g.m_pending_skeleton_flush_toolchange &&
               !g.m_pending_low_tower_z_restore && !g.m_pending_print_temperature_tool &&
               !g.m_pending_temperature_wait_on_tower &&
               !g.m_texture_mapping_line_width_path_ordinal && (in_region || !g.m_active_print_region) &&
               g.m_placeholder_parser_integration.failed_templates.empty() && !g.m_flush_receiver->emitting();
    }

    // These are the persistent variables updated by set_extruder(). All
    // position and extrusion placeholders are refreshed by the next call to
    // update_from_gcodewriter(), including the current cumulative volumes.
    static DynamicConfig tool_variables(GCode& g)
    {
        DynamicConfig variables;
        for (const char* key : {"current_extruder", "retraction_distance_when_cut",
                                "retraction_distances_when_cut", "long_retraction_when_cut"})
            if (const auto* option = g.placeholder_parser().option(key))
                variables.set_key_value(key, option->clone());
        return variables;
    }
};

bool IdlePurgeReplay::uses_mixed_paths(const LayerTools& tools)
{
    if (!tools.raw_mixed_filament_ids_0based.empty() || !tools.mixed_sub_layer_groups.empty() ||
        !tools.mixed_filament_resolution.empty() || !tools.mixed_slot_order_anchor_0based.empty())
        return true;
    if (tools.num_physical == 0)
        return tools.has_mixed_filaments;

    // Support and interface slots can be resolved to physical tools without
    // ever entering the model's raw slot list. Their original IDs are 1-based.
    const auto virtual_slot = [&](unsigned id) { return id >= tools.num_physical; };
    return std::any_of(tools.active_runtime_filament_ids_1based.begin(), tools.active_runtime_filament_ids_1based.end(),
                       [&](unsigned id) { return id > tools.num_physical; }) ||
           std::any_of(tools.logical_filament_order_0based.begin(), tools.logical_filament_order_0based.end(), virtual_slot) ||
           std::any_of(tools.extruders.begin(), tools.extruders.end(), virtual_slot);
}

struct IdlePurgeReplay::Cache
{
    using Fields = IdlePurgeCheckpoint;
    // A model region contains no tool changes or scripts. Its configuration
    // and active region have just been applied by the caller. Keep the motion
    // checkpoint small enough to store two of them per extrusion group.
    struct MotionState {
        decltype(Fields::copy(Fields::motion(std::declval<GCode&>()))) motion;
        decltype(Fields::copy(Fields::layer(std::declval<GCode&>()))) layer;
        std::vector<decltype(Fields::copy(Fields::extrusion(std::declval<Extruder&>())))> extrusion;
        std::vector<double> absolute;
        unsigned int active;
        SmoothSpeedAcc::ReplayState limits;
        Wipe wipe;
        InfillStartSpeed infill;
        bool disabled_once, external_once, lift_z;

        explicit MotionState(GCode& g) :
            motion(Fields::motion(g)), layer(Fields::layer(g)), active(g.m_writer.extruder()->id()),
            limits(g.m_smoothSpeedAcc->replay_state()), wipe(g.m_wipe), infill(g.m_infill_start_speed),
            disabled_once(g.m_avoid_crossing_perimeters.disabled_once()),
            external_once(g.m_avoid_crossing_perimeters.used_external_mp_once()),
            lift_z(g.m_need_change_layer_lift_z)
        {
            Fields::capture_extruders(g, *this);
        }

        bool matches(GCode& g) const
        {
            return active == g.m_writer.extruder()->id() && motion == Fields::motion(g) &&
                   layer == Fields::layer(g) && Fields::extruders_match(g, *this) &&
                   lift_z == g.m_need_change_layer_lift_z &&
                   wipe.enable == g.m_wipe.enable && wipe.path.points == g.m_wipe.path.points &&
                   infill.remaining_volume() == g.m_infill_start_speed.remaining_volume() &&
                   infill.flow_limit() == g.m_infill_start_speed.flow_limit() &&
                   disabled_once == g.m_avoid_crossing_perimeters.disabled_once() &&
                   external_once == g.m_avoid_crossing_perimeters.used_external_mp_once();
        }

        void restore(GCode& g, const MotionState& start, double weight_shift) const
        {
            g.m_smoothSpeedAcc->restore_replay(limits, weight_shift);
            Fields::restore_extruders(g, *this, start);
            Fields::motion(g) = motion;
            Fields::layer(g) = layer;
            g.m_need_change_layer_lift_z = lift_z;
            g.m_wipe = wipe;
            g.m_infill_start_speed = infill;
            g.m_avoid_crossing_perimeters.reset_once_modifiers();
            if (disabled_once) g.m_avoid_crossing_perimeters.disable_once();
            if (external_once) g.m_avoid_crossing_perimeters.use_external_mp_once();
            g.m_retract_when_crossing_perimeters.reset();
            g.m_indexed_layer_regions = nullptr;
            g.m_layer_region_index.clear();
        }
    };

    struct State : MotionState {
        decltype(Fields::copy(Fields::tools(std::declval<GCode&>()))) tools;
        std::size_t external_count;
        PrintObjectConfig object;
        PrintRegionConfig region;
        DynamicConfig variables;
        NoWipeTowerPrintStartHistory history;

        explicit State(GCode& g) :
            MotionState(g), tools(Fields::tools(g)), external_count(g.m_no_wipe_tower_external_flush_count),
            object(g.m_config), region(g.m_config), variables(Fields::tool_variables(g)),
            history(g.m_no_wipe_tower_print_start_history) {}

        bool matches(GCode& g) const
        {
            return MotionState::matches(g) && tools == Fields::tools(g) &&
                   object == static_cast<const PrintObjectConfig&>(g.m_config) &&
                   region == static_cast<const PrintRegionConfig&>(g.m_config) &&
                   variables == Fields::tool_variables(g) &&
                   Fields::history_matches(history, g.m_no_wipe_tower_print_start_history);
        }

        // Intermediate checkpoints survive a replay too. Their positions and
        // retract state are identical, but the new prefix may have spent a
        // different amount of filament and made different external visits.
        void rebase_totals(const State& start, const State& live, double weight_shift)
        {
            limits.rebase_peak(live.limits.peak_weight_g, weight_shift);
            for (size_t i = 0; i < absolute.size(); ++i)
                absolute[i] += live.absolute[i] - start.absolute[i];
            external_count = live.external_count + (external_count - start.external_count);
        }

        void restore(GCode& g, const State& start, double weight_shift) const
        {
            MotionState::restore(g, start, weight_shift);
            Fields::tools(g) = tools;
            g.m_no_wipe_tower_external_flush_count += external_count - start.external_count;
            static_cast<PrintObjectConfig&>(g.m_config) = object;
            static_cast<PrintRegionConfig&>(g.m_config) = region;
            g.placeholder_parser().config_writable().apply(variables, true);
            g.m_no_wipe_tower_print_start_history = history;
        }
    };
    // Apart from recalculated tool/receiver plans, locked-zag fills are the
    // part of the geometry rebuilt by Print::process_impl during these passes.
    // Compare scalar identities exactly, never use an infill allocation address
    // as the identity of regenerated motion.
    struct Input {
        std::string bytes;
        size_t plan_begin = 0, plan_size = 0;
        bool valid = true;

        std::string_view planned() const { return std::string_view(bytes).substr(plan_begin, plan_size); }

        template<class... T> void add(const T&... v)
        {
            static_assert((std::is_trivially_copyable_v<T> && ...));
            (bytes.append(reinterpret_cast<const char*>(&v), sizeof(v)), ...);
        }
        void geometry(const ExtrusionEntity* e)
        {
            if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(e)) {
                add(collection->entities.size(), collection->no_sort, collection->can_reverse());
                for (const auto* root : collection->entities) geometry(root);
            } else {
                const auto hash = e ? FlushReceiver::support_receiver_entity_fingerprint(*e) : 0;
                valid &= hash != 0;
                add(hash);
            }
        }
        void receiver(const FlushReceiver::ReceiverReservation& r)
        {
            add(r.kind, r.support_source, r.source_generation, r.support_dependency_generation,
                r.support_program_id, r.support_program_fingerprint, r.object, r.object_id, r.instance_id,
                r.source_layer, r.support_layer, r.region, r.source_layer_id, r.region_id,
                r.source_entity_index, r.original_extruder, r.expected_print_mm3, r.credit_mm3,
                r.ordinary_partial, r.source_begin_mm3, r.source_end_mm3, r.source_fingerprint,
                r.output_fingerprint, r.fragment_id, r.support_member_begin, bool(r.previous_part));
            if (r.previous_part) {
                const auto& p = *r.previous_part;
                add(p.object_id, p.instance_id, p.source_layer_id, p.region_id, p.source_entity_index, p.kind, p.fragment_id);
            }
            add(r.support_members.size());
            for (const auto& m : r.support_members)
                add(m.root_index, m.entity, m.geometry_fingerprint, m.expected_print_mm3,
                    m.available_credit_mm3, m.credit_mm3, m.is_wall);
            // Both ordering obligations belong to this layer's dispatch. Bind
            // even empty protection windows to the finalized native generation.
            add(r.tree_predecessors.size());
            for (const auto& p : r.tree_predecessors)
                add(p.root_index, p.entity, p.source_generation, p.geometry_fingerprint, p.original_extruder);
            const auto& w = r.tree_protection_window;
            add(w.source_generation, w.region_index, w.component_id, w.region_scoped, w.geometry_fingerprint, w.roots.size());
            for (const auto& p : w.roots)
                add(p.root_index, p.entity, p.source_generation, p.geometry_fingerprint, p.original_extruder);
            add(bool(r.output));
            if (r.output) geometry(r.output.get());
        }
        void plan(const FlushReceiver::LayerPlan& p)
        {
            add(p.transitions.size(), p.remainders.size());
            for (const auto& t : p.transitions) {
                add(t.print_z, t.occurrence, t.old_filament_id, t.new_filament_id, t.required_mm3,
                    t.external_min_mm3, t.external_mm3, t.internal_credit_mm3, t.receivers.size());
                for (const auto& r : t.receivers) receiver(r);
            }
            for (const auto& r : p.remainders) receiver(r);
        }
        void sources(const Print& print, const LayerTools& tools, const std::vector<GCode::LayerToPrint>& layers)
        {
            add(tools.print_z, tools.layer_index, tools.layer_height, tools.has_support, tools.has_object,
                tools.has_skirt, tools.preserve_extruder_order, tools.extruder_override, tools.extruders.size());
            for (auto id : tools.extruders) add(id);
            add(layers.size());
            for (const auto& l : layers) {
                add(l.original_object, l.object_layer, l.support_layer);
                if (const Layer* object = l.object_layer) {
                    add(object->id(), object->print_z, object->height, object->regions().size());
                    for (const LayerRegion* region : object->regions()) {
                        add(region, region->region().identity_hash());
                        geometry(&region->perimeters);
                        geometry(&region->fills);
                    }
                }
                if (const auto* support = l.support_layer) {
                    add(support->id(), support->print_z, support->height);
                    geometry(&support->support_fills);
                }
            }
            const auto& planned = tools.wiping_extrusions().flush_receiver_plan();
            plan_begin = bytes.size();
            plan(planned);
            plan_size = bytes.size() - plan_begin;
            const auto& audit = print.flush_receiver_density_targets();
            for (const auto& t : planned.transitions) {
                const auto key = FlushReceiver::make_density_event_key(
                    t.print_z, t.old_filament_id, t.new_filament_id, t.occurrence);
                const auto a = std::find_if(audit.begin(), audit.end(), [&](const auto& v) { return v.key == key; });
                add(a != audit.end(), print.no_tower_thermal_purge_volume(t.print_z, t.old_filament_id, t.new_filament_id));
                if (a != audit.end())
                    add(a->requested_density, a->selected_target, a->predicted_credit_mm3, a->actual_covered,
                        a->expected_required_mm3, a->expected_floor_mm3);
            }
        }
    };

    struct Entry {
        Input input;
        LayerResult raw{};
        NoWipeTowerPrintStartHistory starts;
        // Prepared plans usually match the input. Keep a second copy only
        // for a different authorized result (for example, a refunded claim).
        std::string prepared;
        bool as_planned = false;
        bool has_text = false;
    };
    explicit Cache(size_t limit) : budget(limit) {}
    const size_t budget;
    std::optional<IdlePurgeMotion> motion;
    bool capture_layers = true;
    const Print* owner = nullptr;
    std::vector<Entry> entries;
    std::vector<std::unique_ptr<State>> states, next;
    std::unique_ptr<PrintConfig> config;
    std::string context;
    Window changed{};
    std::vector<unsigned char> regenerate;
    std::size_t bytes = 0;
    std::size_t current = 0;
    bool active = false;
    bool complete = false;
    size_t mismatched = 0, unverified = 0, invalid = 0, dropped = 0;

    // A tower visit owns its cursor, script context, temperature waits and
    // periodic-flush registrations. Only cache model text between those visits,
    // after the region and the direction of reversible fills have been chosen.
    struct ModelBlock {
        MotionState start, end;
        std::string input, raw;

        size_t bytes() const
        {
            const auto extra = [](const MotionState& s) {
                return s.wipe.path.points.capacity() * sizeof(Point) +
                       s.wipe.path.fitting_result.capacity() * sizeof(PathFittingData) +
                       s.absolute.capacity() * sizeof(double) +
                       s.extrusion.capacity() * sizeof(s.extrusion.front());
            };
            return sizeof(*this) + extra(start) + extra(end) + input.capacity() + raw.capacity();
        }
    };
    std::map<std::pair<size_t, size_t>, ModelBlock> model;
    bool tower = false;
    size_t group = 0, last_reused = size_t(-1), reused_groups = 0;
    std::unordered_map<const Layer*, bool> wide_layers;

    static bool model_boundary(GCode& g)
    {
        return Fields::at_boundary(g, true) && g.m_layer && g.m_time_flush_uses_tower &&
               !g.m_mixed_sublayer_travel_pending && !g.m_solid_skeleton_mode_active &&
               !g.m_solid_skeleton_tail_wipe_pending && !g.m_solid_skeleton_prime_entrance_trim_pending &&
               !g.m_flush_into_skeleton_tail_wipe_enabled && !g.m_flush_into_skeleton_center_start_enabled &&
               !g.m_pending_skeleton_flush_gcode_generator;
    }

    template<class Emit>
    void emit_model(GCode& g, std::string& text, size_t region, bool walls,
                    const ExtrusionEntitiesPtr& paths, Emit emit)
    {
        const auto key = std::make_pair(current, group++);
        if (!model_boundary(g)) {
            emit();
            return;
        }
        Input input;
        input.add(region, walls, g.m_enable_loop_clipping, g.m_enable_cooling_markers, g.m_enable_extrusion_role_markers,
                  g.m_time_flush_layer_safe, paths.size());
        for (const auto* path : paths) {
            input.add(path, walls ? path->get_cooling_node() : -1);
            input.geometry(path);
        }
        if (!input.valid) {
            ++invalid;
            emit();
            return;
        }
        auto it = model.find(key);
        if (it != model.end()) {
            const auto& block = it->second;
            if (block.input == input.bytes && block.start.matches(g)) {
                const double shift = Fields::weight_shift_g(g, block.start);
                if (g.m_smoothSpeedAcc->can_replay(block.start.limits, block.end.limits, shift)) {
                    text += block.raw;
                    block.end.restore(g, block.start, shift);
                    if (last_reused != current) {
                        ++g.m_idle_replay->m_reused;
                        last_reused = current;
                    }
                    ++reused_groups;
                    return;
                }
            }
            ++mismatched;
            bytes -= block.bytes();
            model.erase(it);
        }
        if (budget - bytes < sizeof(ModelBlock) + input.bytes.size()) {
            ++dropped;
            emit();
            return;
        }
        MotionState start(g);
        const size_t offset = text.size();
        emit();
        if (offset == text.size() || !model_boundary(g)) return;
        if (text.size() - offset > budget - bytes) {
            ++dropped;
            return;
        }
        ModelBlock block{std::move(start), MotionState(g), std::move(input.bytes), text.substr(offset)};
        const size_t cost = block.bytes();
        if (cost > budget - bytes) {
            ++dropped;
            return;
        }
        bytes += cost;
        model.emplace(key, std::move(block));
    }

    void discard(Entry& entry, bool over_budget = true)
    {
        bytes -= entry.raw.gcode.capacity() + entry.prepared.capacity();
        std::string().swap(entry.raw.gcode);
        std::string().swap(entry.prepared);
        bytes += entry.raw.gcode.capacity() + entry.prepared.capacity();
        entry.has_text = false;
        if (over_budget) ++dropped;
    }

    static bool safe_script(const std::string& script)
    {
        // Substitutions involving wall clock, RNG or running filament totals
        // cannot safely be reused after a timing correction.
        for (const char* token : {"random", "timestamp", "year", "month", "day", "hour", "minute", "second", "extruded_", "global "})
            if (script.find(token) != std::string::npos) return false;
        return true;
    }

    static bool eligible(const Print& print, const GCode& g)
    {
        const auto& c = print.config();
        if (g.m_wipe_tower) {
            if (g.m_wipe_tower->tower_only() || g.m_solid_skeleton_mode_active)
                return false;
        } else if (!g.m_track_no_tower_idle_changes || g.m_collect_external_purges || g.m_idle_purge_analysis ||
                   !automatic_no_wipe_tower_mode_enabled(print) || !FlushReceiver::global_eligibility(print) ||
                   !c.time_flush_gcode.value.empty() || g.m_time_flush_toolchanges || print.has_skirt()) {
            return false;
        }
        if (g.m_spiral_vase || g.m_enable_exclude_object || g.m_belt ||
            print.calib_mode() != CalibMode::Calib_None || !c.use_relative_e_distances.value ||
            c.reduce_crossing_wall.value || (c.pathological_segment_protection_enable.value && !g.m_idle_purge_analysis) ||
            !safe_script(c.before_layer_change_gcode.value) || !safe_script(c.layer_change_gcode.value) ||
            !safe_script(c.change_filament_gcode.value) || !safe_script(c.time_lapse_gcode.value) ||
            !safe_script(c.machine_start_gcode.value))
            return false;
        if (!print.texture_mapping_manager().serialize_definitions().empty() ||
            std::any_of(c.material_flow_dependent_temperature.values.begin(),
                        c.material_flow_dependent_temperature.values.end(), [](auto v) { return v != 0; }))
            return false;
        for (const auto& script : c.filament_start_gcode.values) if (!safe_script(script)) return false;
        for (const auto& script : c.filament_end_gcode.values) if (!safe_script(script)) return false;
        // A matching departure factor does not prove that the protection zones
        // inside a cached layer or model block still match the current analysis.
        for (const auto* object : print.objects())
            if (object->config().enable_island_detection.value ||
                object->zaa_slice_decision().is_supported() || object->config().seam_position.value == spRandom)
                return false;
        return true;
    }
    template<class Tasks, class Layers>
    void begin(GCode& g, const Print& print, const std::vector<const PrintInstance*>& instances,
               const Tasks& tasks, const Layers& layers)
    {
        const size_t n = tasks.size();
        const bool with_tower = g.m_wipe_tower != nullptr;
        const bool available = complete && owner == &print && tower == with_tower && (tower || n == entries.size());
        complete = false;
        active = tower = false;
        mismatched = unverified = invalid = dropped = reused_groups = 0;
        last_reused = size_t(-1);
        if (!capture_layers || budget == 0 || n < 8 || n > 4096 || n != layers.size() || !eligible(print, g)) {
            entries.clear();
            states.clear();
            model.clear();
            bytes = 0;
            return;
        }
        // Only the infill and receiver plans may be replaced during a replan.
        // A new slice, different placement or a changed printer invalidates every block.
        Input identity;
        for (const auto* instance : instances)
            identity.add(instance, instance->print_object, instance->model_instance, instance->id,
                         instance->shift.x(), instance->shift.y());
        for (const auto* object : print.objects())
            identity.add(object, object->step_state_with_timestamp(posSlice).timestamp,
                         object->step_state_with_timestamp(posPerimeters).timestamp);
        if (with_tower) {
            identity.add(n);
            for (const auto* object : print.objects())
                identity.add(object->step_state_with_timestamp(posInfill).timestamp,
                             object->step_state_with_timestamp(posSimplifyPath).timestamp);
            for (const auto& task : tasks)
                if (task.layer_tools.custom_gcode || uses_mixed_paths(task.layer_tools) ||
                    task.solid_skeleton_task_mode != SolidSkeletonLayerTaskMode::Normal)
                    return;
        }
        const bool prior = available && config && *config == print.config() && context == identity.bytes;
        if (!prior) {
            config = std::make_unique<PrintConfig>(print.config());
            context = std::move(identity.bytes);
            entries.clear();
            if (!with_tower) entries.resize(n);
            states.clear();
            model.clear();
            bytes = 0;
        }
        if (with_tower) {
            owner = &print;
            tower = true;
            return;
        }
        bytes = 0;
        next.clear();
        next.resize(n + 1);
        regenerate.assign(n, 0);
        size_t first = n, end = 0;
        for (size_t i = 0; i < n; ++i) {
            if (print.canceled())
                throw CanceledException();
            const auto& task = tasks[i];
            const auto& tools = task.layer_tools;
            if (task.source_layer_idx != i || task.extruder_begin != 0 || task.extruder_end != size_t(-1) ||
                tools.custom_gcode || uses_mixed_paths(tools) || tools.extruders.empty() ||
                task.solid_skeleton_task_mode != SolidSkeletonLayerTaskMode::Normal)
                return;
            Input input;
            input.sources(print, tools, layers[i].second);
            auto& entry = entries[i];
            if (!input.valid || (prior && !entry.input.valid)) ++invalid;
            if (!prior || !input.valid || !entry.input.valid || input.bytes != entry.input.bytes) {
                // Separated corrections need not invalidate everything between them.
                const Window guard = expand(n, i, i + 1);
                std::fill(regenerate.begin() + guard.first, regenerate.begin() + guard.end, 1);
                first = std::min(i, first);
                end = i + 1;
            }
            // A capacity miss loses only this layer's text. Its exact input
            // is still available for the normal change and guard-band checks.
            if (!entry.has_text) regenerate[i] = 1;
            input.bytes.shrink_to_fit();
            entry.input = std::move(input);
            bytes += entry.input.bytes.capacity() + entry.raw.gcode.capacity() + entry.prepared.capacity();
        }
        // A replan can enlarge the keys of already cached layers. Evict
        // from the top, preserving the prefix and its verified checkpoints.
        for (size_t i = n; bytes > budget && i > 0;) {
            --i;
            discard(entries[i]);
            regenerate[i] = 1;
        }
        if (bytes > budget) {
            entries.clear();
            states.clear();
            bytes = 0;
            return;
        }
        owner = &print;
        changed = expand(n, first, end);
        active = true;
    }

    // Validation batches are a throughput limit, not an invalidation unit.
    // Keep a checkpoint at each usable layer boundary so a small correction
    // may split a batch without losing its unchanged prefix and suffix.
    bool can_start(size_t i) const
    {
        return active && !states.empty() && i >= 2 && i < entries.size() - 2 &&
               !regenerate[i] && states[i] && next[i];
    }

    void prepared(const GCode& g, const FlushReceiver::LayerPlan& execution)
    {
        if (!active) return;
        auto& e = entries[current];
        Input signature;
        signature.plan(execution);
        e.input.valid &= signature.valid;
        e.starts = g.m_no_wipe_tower_print_start_history;
        bytes -= e.prepared.capacity();
        e.as_planned = e.input.planned() == signature.bytes;
        if (e.as_planned) {
            std::string().swap(e.prepared);
        } else {
            signature.bytes.shrink_to_fit();
            e.prepared = std::move(signature.bytes);
        }
        bytes += e.prepared.capacity();
    }

    void save(GCode& g, size_t i, const LayerResult& raw)
    {
        if (!active) return;
        auto& e = entries[i];
        // The outer two layers and the guard around an invalid input will
        // always regenerate next time. Leave that space for usable layers.
        const auto guard = expand(entries.size(), i, i + 1);
        if (i < 2 || i + 2 >= entries.size() ||
            std::any_of(entries.begin() + guard.first, entries.begin() + guard.end,
                        [](const Entry& candidate) { return !candidate.input.valid; })) {
            discard(e, false);
        } else if (bytes - e.raw.gcode.capacity() + raw.gcode.size() > budget) {
            discard(e);
        } else {
            bytes -= e.raw.gcode.capacity();
            e.raw = raw;
            e.has_text = true;
            bytes += e.raw.gcode.capacity();
            if (bytes > budget) discard(e); // Account for allocator rounding.
        }
        if (i + 1 >= 2 && i + 1 <= entries.size() - 2 && Fields::at_boundary(g))
            next[i + 1] = std::make_unique<State>(g);
    }

    // Re-prepare the current live claims in an isolated session. It must
    // authorize precisely the same ordered plan that finished execution when
    // cached, including refunds. The surrounding TreeValidationBatch still
    // closes every native support source before a result leaves the generator.
    bool verify(const Print& print, GCode& g, size_t i, const LayerTools& tools,
                const std::vector<GCode::LayerToPrint>& layers) const
    {
        std::vector<FlushReceiver::EventLayer> sources;
        const Layer* first_object = nullptr;
        const Layer* first_support = nullptr;
        for (const auto& l : layers) {
            sources.push_back({l.object_layer, l.support_layer, l.original_object});
            if (!first_object) first_object = l.object_layer;
            if (!first_support) first_support = l.support_layer;
        }
        auto* layer = first_object ? first_object : first_support;
        if (!layer) return false;
        FlushReceiver::ExportSession probe;
        const auto& e = entries[i];
        const auto checked = probe.prepare_event(
            {print, sources, tools, g.m_config, g.m_enable_exclude_object, e.starts, layer->print_z},
            tools.wiping_extrusions().flush_receiver_plan());
        Input signature;
        signature.plan(checked);
        const std::string_view expected = e.as_planned ? e.input.planned() : std::string_view(e.prepared);
        return signature.valid && expected == signature.bytes;
    }

    template<class Tasks, class Layers>
    bool replay(GCode& g, const Print& print, size_t& cursor, const Tasks& tasks, const Layers& layers,
                std::vector<LayerResult>& validated, size_t max_layers, size_t& batch_size, size_t byte_limit)
    {
        const size_t n = entries.size(), begin = cursor;
        if (!can_start(begin) || !Fields::at_boundary(g))
            return false;
        const size_t limit = std::min(n - 2, begin + max_layers - validated.size());
        size_t end = begin;
        size_t total = batch_size;
        while (end < limit && total < byte_limit && !regenerate[end] && states[end + 1]) {
            total += entries[end].raw.gcode.size();
            ++end;
        }
        if (end == begin) return false;
        if (!states[begin]->matches(g)) {
            ++mismatched;
            return false;
        }
        const double weight_shift = Fields::weight_shift_g(g, *states[begin]);
        if (!g.m_smoothSpeedAcc->can_replay(states[begin]->limits, states[end]->limits, weight_shift)) {
            ++mismatched;
            return false;
        }
        for (size_t i = begin; i < end; ++i) {
            if (print.canceled())
                throw CanceledException();
            if (!verify(print, g, i, tasks[i].layer_tools, layers[i].second)) {
                ++unverified;
                return false;
            }
        }
        for (size_t i = begin; i < end; ++i) {
            if (print.canceled())
                throw CanceledException();
            prepare_quality_layer(g.m_extrusion_quality_estimator, layers[i].second);
            const auto& entry = entries[i];
            validated.emplace_back(entry.raw);
            gcode_diff_layer(&g, "01-generated", entry.raw, entry.raw.gcode);
        }
        states[end]->restore(g, *states[begin], weight_shift);
        for (size_t i = begin + 1; i < end; ++i) {
            next[i] = std::move(states[i]);
            next[i]->rebase_totals(*states[begin], *next[begin], weight_shift);
        }
        next[end] = std::make_unique<State>(g);
        g.m_idle_replay->m_reused += end - begin;
        batch_size = total;
        cursor = end;
        return true;
    }

    void finish(size_t reused, const FlushReceiver::NativeSupportMotionAudit& audit)
    {
        if (motion)
            BOOST_LOG_TRIVIAL(warning) << "[IdlePurgeMotion] hits=" << motion->hits << " misses=" << motion->misses
                                    << " cached_bytes=" << motion->bytes()
                                    << " support_scans=" << audit.scans() << " support_hits=" << audit.hits();
        if (tower) {
            complete = true;
            BOOST_LOG_TRIVIAL(warning) << "[IdlePurgeReplay] tower model_layers=" << reused
                                       << " groups=" << reused_groups << "/" << model.size() << " cached_bytes=" << bytes
                                       << " invalid=" << invalid << " state_misses=" << mismatched << " dropped=" << dropped;
            return;
        }
        if (!active) return;
        states = std::move(next);
        active = false;
        complete = bytes <= budget;
        BOOST_LOG_TRIVIAL(warning) << "[IdlePurgeReplay] changed_span=[" << changed.first << "," << changed.end
                                   << ") reused=" << reused << "/" << entries.size() << " cached_bytes=" << bytes
                                   << " invalid_layers=" << invalid << " state_misses=" << mismatched
                                   << " plan_misses=" << unverified << " dropped=" << dropped;
    }
};

IdlePurgeReplay::IdlePurgeReplay(std::size_t max_bytes) : m_cache(std::make_unique<Cache>(max_bytes)) {}
std::size_t IdlePurgeReplay::cached_bytes() const { return m_cache->bytes; }
IdlePurgeReplay::~IdlePurgeReplay() = default;

void IdlePurgeReplay::attach(GCode& candidate, SeamPlacer* prepared, std::size_t previous_moves)
{
    // Layer seam indices contain references to other members of the same
    // map node. Transfer nodes intact and leave the old generator disposable.
    m_prepared_seams = prepared && !prepared->m_seam_per_object.empty();
    if (m_prepared_seams)
        candidate.m_seam_placer.m_seam_per_object.swap(prepared->m_seam_per_object);
    m_previous_moves = previous_moves;
    m_reused = 0;
    candidate.m_idle_replay = this;
}

void IdlePurgeReplay::attach_timing(GCode& candidate, SeamPlacer* prepared, std::size_t previous_moves)
{
    attach(candidate, prepared, previous_moves);
    m_cache->capture_layers = prepared != nullptr;
    if (!m_cache->motion) m_cache->motion.emplace();
    m_cache->motion->hits = m_cache->motion->misses = 0;
}

void IdlePurgeReplay::invalidate_motion()
{
    m_cache->motion.reset();
    m_cache->wide_layers.clear();
}
