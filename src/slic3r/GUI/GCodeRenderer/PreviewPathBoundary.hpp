#pragma once

#include "ColorBandLOD.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/Print.hpp"
#include <unordered_set>

namespace Slic3r::GUI {

inline bool mixed_object_preserves_boundary(const Print& print, const PrintObject& object, bool sublayers)
{
    std::vector<unsigned int> tools;
    print.collect_object_runtime_extruders(object, tools);
    bool uses_mixed = false;
    for (unsigned int tool : tools) {
        const MixedFilament* filament = print.mixed_filament_manager().mixed_filament_from_id(
            tool + 1, print.config().filament_diameter.size());
        if (!filament || !filament->enabled || filament->deleted)
            continue;
        if (!ColorBandLOD::enabled_for_slice(filament->gradient_enabled, sublayers))
            return false;
        uses_mixed = true;
    }
    return uses_mixed;
}

inline std::vector<bool> mixed_model_paths(const GCodeProcessorResult& result, const Print* print)
{
    std::unordered_set<int> mixed;
    if (print && print->mixed_filament_manager().enabled_count() > 0)
        for (const PrintObject* object : print->objects())
            if (mixed_object_preserves_boundary(*print, *object, result.mixed_color_sublayer))
                for (const PrintInstance& instance : object->instances())
                    if (instance.model_instance)
                        mixed.insert(int(instance.model_instance->get_labeled_id()));

    if (mixed.empty())
        return {};
    const bool all_mixed = mixed.size() == print->num_object_instances();
    std::vector<ColorBandLOD::ObjectBounds> bounds;
    if (!all_mixed && result.mixed_color_sublayer) {
        // Sublayer passes can omit OBJECT_ID. Resolve the whole model instance,
        // including assemblies, in the same world coordinates as the preview.
        constexpr float margin = 0.05f;
        const float z_offset = float(print->config().z_offset.value);
        for (const PrintObject* object : print->objects())
            for (const PrintInstance& instance : object->instances()) {
                if (!instance.model_instance)
                    continue;
                const auto box = object->model_object()->instance_bounding_box(*instance.model_instance, false);
                bounds.push_back({{float(box.min.x()) - margin, float(box.min.y()) - margin},
                                  {float(box.max.x()) + margin, float(box.max.y()) + margin},
                                  int(instance.model_instance->get_labeled_id()),
                                  float(box.min.z()) + z_offset - margin, float(box.max.z()) + z_offset + margin});
            }
    }

    std::vector<bool> preserve(result.moves.size(), false);
    for (size_t id = 1; id < result.moves.size(); ++id) {
        const auto& move = result.moves[id];
        if (move.type != EMoveType::Extrude)
            continue;
        const auto role = move.extrusion_role;
        if (is_perimeter(role) || is_infill(role) || role == erGapFill) {
            if (all_mixed) {
                preserve[id] = true;
                continue;
            }
            int owner = id < result.object_id_by_move_id.size() ? result.object_id_by_move_id[id] : -1;
            if (!bounds.empty()) {
                const auto& start = result.moves[id - 1].position;
                const auto& end = move.position;
                const float z = end.z() - 0.5f * move.height;
                owner = ColorBandLOD::object_for_segment(bounds, {start.x(), start.y()}, {end.x(), end.y()}, z);
                if (mixed.count(owner) && move.is_arc_move_with_interpolation_points())
                    for (const auto& p : move.interpolation_points)
                        if (ColorBandLOD::object_for_segment(bounds, {p.x(), p.y()}, {p.x(), p.y()}, z) != owner) {
                            owner = ColorBandLOD::unresolved_object_id;
                            break;
                        }
            }
            preserve[id] = mixed.count(owner) != 0;
        }
    }
    return preserve;
}

} // namespace Slic3r::GUI
