#include "Print.hpp"

#include "CustomGCode.hpp"
#include "GCode.hpp"
#include "Layer.hpp"

#include <algorithm>
#include <limits>

namespace Slic3r {

std::vector<unsigned int> Print::collect_filament_compatibility_usage(bool final_paths) const
{
    constexpr unsigned int no_tool = std::numeric_limits<unsigned int>::max();
    this->throw_if_canceled();
    const size_t num_physical = std::max(m_config.filament_colour.size(), m_config.filament_diameter.size());

    // These assignments are known before slicing. Support and tower settings
    // are deliberately excluded until their paths have actually been generated.
    // Saved per-layer tool changes may be ignored or superseded before an
    // actual layer. Their consumed tools are checked in the final ordering.
    std::vector<unsigned int> model_tools = this->object_extruders();

    if (!final_paths) {
        // An effective first-layer switch can replace the original model tool
        // completely. In this case only the final generated paths establish
        // which filament is used, so defer the entire model check.
        const bool accepts_tool_changes = model_tools.size() == 1 &&
            m_mixed_filament_mgr.total_filaments(num_physical) > 1 &&
            !(m_config.print_sequence == PrintSequence::ByObject && this->num_object_instances() > 1);
        const auto custom_gcodes = m_model.plates_custom_gcodes.find(m_model.curr_plate_index);
        if (accepts_tool_changes && custom_gcodes != m_model.plates_custom_gcodes.end() &&
            !CustomGCode::custom_tool_changes(custom_gcodes->second,
                                             m_mixed_filament_mgr.total_filaments(num_physical)).empty())
            return {};
        sort_remove_duplicates(model_tools);
        return model_tools;
    }

    std::vector<unsigned int> used_tools;
    std::vector<unsigned int> tower_tools;
    const auto collect_tower_paths = [&tower_tools](const WipeTower::ToolChangeResult &result) {
        for (const auto &extrusion : result.extrusions)
            if (extrusion.width > 0.f)
                tower_tools.emplace_back(extrusion.tool);
    };
    if (m_wipe_tower_data.priming)
        for (const auto &result : *m_wipe_tower_data.priming)
            collect_tower_paths(result);
    for (const auto &layer : m_wipe_tower_data.tool_changes) {
        this->throw_if_canceled();
        for (const auto &result : layer)
            collect_tower_paths(result);
    }
    if (m_wipe_tower_data.final_purge)
        collect_tower_paths(*m_wipe_tower_data.final_purge);
    sort_remove_duplicates(tower_tools);

    // ToolOrdering may insert a dedicated tower filament before any tower
    // geometry exists. Do not count that setting alone as actual consumption.
    // Preserve it when the same filament can also print a model/support path.
    const int tower_filament = this->creality_wipe_tower_filament();
    const unsigned int tower_tool = tower_filament > 0 ? unsigned(tower_filament - 1) : no_tool;
    bool tower_has_other_use = false;

    std::vector<coordf_t> skirt_done;
    const auto collect_ordering = [&](const ToolOrdering &ordering, const PrintObject *only_object) {
        const auto &tools = ordering.all_extruders();
        used_tools.insert(used_tools.end(), tools.begin(), tools.end());
        if (tower_tool == no_tool || tower_has_other_use ||
            std::binary_search(tower_tools.begin(), tower_tools.end(), tower_tool))
            return;

        // A combined skirt is emitted by the first physical tool on each
        // eligible layer, even if that tool has no model geometry of its own.
        if (m_config.skirt_type == stCombined && this->has_skirt() && !m_skirt.empty()) {
            for (const LayerTools &layer_tools : ordering) {
                if (!layer_tools.has_skirt ||
                    (!skirt_done.empty() && layer_tools.print_z <= skirt_done.back() + EPSILON) ||
                    (!skirt_done.empty() && skirt_done.size() >= size_t(m_config.skirt_height.value) && !this->has_infinite_skirt()))
                    continue;
                const auto first_physical_tool = std::find_if(layer_tools.extruders.begin(), layer_tools.extruders.end(),
                    [&](unsigned int tool) { return tool < num_physical; });
                if (first_physical_tool == layer_tools.extruders.end())
                    continue;
                skirt_done.emplace_back(layer_tools.print_z);
                if (*first_physical_tool == tower_tool) {
                    tower_has_other_use = true;
                    return;
                }
            }
        }
        if (std::find(tools.begin(), tools.end(), tower_tool) == tools.end())
            return;

        const auto collect_other_paths = [&](const PrintObject &object) {
            for (const SupportLayer *layer : object.support_layers()) {
                this->throw_if_canceled();
                if (layer->support_fills.entities.empty())
                    continue;
                const LayerTools &layer_tools = ordering.tools_for_layer(layer->print_z);
                if (!layer_tools.has_extruder(tower_tool))
                    continue;

                // Match GCode::process_layer's support assignment. Merely
                // having automatic support does not make every tool in the
                // ordering an actual support tool. Dedicated-tower mode is
                // exclusive with the skeleton tasks that replace LayerTools;
                // normal tasks start at extruder index zero.
                const ExtrusionRole role = layer->support_fills.role();
                const bool has_support = role == erMixed || role == erSupportMaterial || role == erSupportTransition;
                const bool has_interface = role == erMixed || role == erSupportMaterialInterface;
                unsigned int support_tool = layer_tools.support_filament(object.config().support_filament.value);
                unsigned int interface_tool = layer_tools.support_filament(object.config().support_interface_filament.value);
                bool support_auto = object.config().support_filament.value == 0;
                bool interface_auto = object.config().support_interface_filament.value == 0;
                // These legacy getters only read the override maps.
                auto &wiping = const_cast<WipingExtrusions &>(layer_tools.wiping_extrusions());
                if (support_auto) {
                    const int override_tool = wiping.get_support_extruder_overrides(&object);
                    if (override_tool >= 0) {
                        support_tool = unsigned(override_tool);
                        support_auto = false;
                    }
                }
                if (interface_auto) {
                    const int override_tool = wiping.get_support_interface_extruder_overrides(&object);
                    if (override_tool >= 0) {
                        interface_tool = unsigned(override_tool);
                        interface_auto = false;
                    }
                }
                if (support_auto && !interface_auto) {
                    unsigned int automatic_tool = layer_tools.extruders.front();
                    for (unsigned int tool : layer_tools.extruders) {
                        if (m_config.filament_soluble.get_at(tool) ||
                            (tool == interface_tool && object.config().support_interface_not_for_body))
                            continue;
                        automatic_tool = tool;
                        break;
                    }
                    support_tool = automatic_tool;
                } else if (support_auto || interface_auto) {
                    unsigned int automatic_tool = layer_tools.extruders.front();
                    if (m_config.filament_soluble.get_at(automatic_tool))
                        for (unsigned int tool : layer_tools.extruders)
                            if (!m_config.filament_soluble.get_at(tool)) {
                                automatic_tool = tool;
                                break;
                            }
                    if (support_auto)
                        support_tool = automatic_tool;
                    if (interface_auto)
                        interface_tool = automatic_tool;
                }
                if ((has_support && support_tool == tower_tool) ||
                    (has_interface && interface_tool == tower_tool)) {
                    tower_has_other_use = true;
                    return;
                }
            }

            // Consumed per-layer tool changes and wiping can assign model
            // paths to the dedicated tool. Inspect the generated entities and
            // their resolved assignments, not unconsumed saved events.
            for (const Layer *layer : object.layers()) {
                this->throw_if_canceled();
                const LayerTools &layer_tools = ordering.tools_for_layer(layer->print_z);
                const WipingExtrusions &wiping = layer_tools.wiping_extrusions();
                if (!layer_tools.has_extruder(tower_tool))
                    continue;
                for (const LayerRegion *region : layer->regions()) {
                    for (const ExtrusionEntityCollection *entities : { &region->perimeters, &region->fills }) {
                        for (const ExtrusionEntity *entity : entities->entities) {
                            const auto *extrusions = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                            if (extrusions == nullptr || extrusions->entities.empty())
                                continue;
                            unsigned int normal_tool = layer_tools.extruder(*extrusions, region->region());
                            if (!layer_tools.has_extruder(normal_tool) && normal_tool < num_physical) {
                                if (layer_tools.preserve_extruder_order)
                                    continue;
                                normal_tool = layer_tools.extruders.back();
                            }
                            const auto overrides = wiping.resolved_extruder_overrides(
                                extrusions, object, int(normal_tool), object.instances().size());
                            for (int tool : overrides) {
                                if (tool < 0)
                                    continue;
                                bool uses_tower = layer_tools.resolve_mixed_slot(unsigned(tool)) == tower_tool;
                                for (const auto &group : layer_tools.mixed_sub_layer_groups)
                                    if (group.mixed_slot_0based == unsigned(tool))
                                        uses_tower |= std::find(group.components_0based.begin(), group.components_0based.end(),
                                                                tower_tool) != group.components_0based.end();
                                if (uses_tower) {
                                    tower_has_other_use = true;
                                    return;
                                }
                            }
                        }
                    }
                }
            }
        };
        if (only_object != nullptr)
            collect_other_paths(*only_object);
        else
            for (const PrintObject *object : m_objects) {
                collect_other_paths(*object);
                if (tower_has_other_use)
                    break;
            }
    };

    if (m_config.print_sequence == PrintSequence::ByObject && this->num_object_instances() > 1) {
        // Match GCode's sequential planning, including rebuilding the first
        // object from its own last tool and carrying that tool into each copy.
        const auto instances = sort_object_instances_by_model_order(*this);
        auto instance = instances.begin();
        ToolOrdering ordering;
        unsigned int first_tool = no_tool;
        for (; instance != instances.end(); ++instance) {
            this->throw_if_canceled();
            ordering = ToolOrdering(*(*instance)->print_object, first_tool);
            first_tool = ordering.first_extruder();
            if (first_tool != no_tool)
                break;
        }
        if (instance != instances.end()) {
            const PrintObject *previous_object = (*instance)->print_object;
            unsigned int last_tool = ordering.last_extruder();
            for (; instance != instances.end(); ++instance) {
                this->throw_if_canceled();
                const PrintObject &object = *(*instance)->print_object;
                if (&object != previous_object || ordering.first_extruder() != last_tool) {
                    ordering = ToolOrdering(object, last_tool);
                    if (ordering.first_extruder() == no_tool)
                        continue;
                    last_tool = ordering.last_extruder();
                }
                collect_ordering(ordering, &object);
                previous_object = &object;
            }
        }
    } else if (!m_tool_ordering.empty() && !m_tool_ordering.all_extruders().empty()) {
        // Reuse the final ordering after tower, LockedZag and ZAA planning.
        collect_ordering(m_tool_ordering, nullptr);
    } else {
        // Direct library export may arrive without the normal process cache.
        const bool prime_multi_material = (this->has_wipe_tower() || this->needs_timelapse_tower()) && !this->is_BBL_printer();
        const ToolOrdering ordering(*this, no_tool, prime_multi_material);
        collect_ordering(ordering, nullptr);
    }

    if (tower_tool != no_tool && !tower_has_other_use &&
        !std::binary_search(tower_tools.begin(), tower_tools.end(), tower_tool))
        used_tools.erase(std::remove(used_tools.begin(), used_tools.end(), tower_tool), used_tools.end());
    used_tools.insert(used_tools.end(), tower_tools.begin(), tower_tools.end());
    sort_remove_duplicates(used_tools);
    return used_tools;
}

} // namespace Slic3r
