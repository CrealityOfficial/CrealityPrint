#pragma once

#include "SlicerBridgeObjectContract.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include <nlohmann/json.hpp>
#include <string>

namespace Slic3r { namespace GUI { namespace Bridge { namespace ObjectTarget {

// Resolve an object's plate without borrowing the current UI selection. Multiple
// instances on one plate share a baseline; cross-plate instances need an explicit target.
inline bool ResolveInstance(Plater& plater, int object_index, const nlohmann::json& params,
                            int& instance_index, int& plate_index, nlohmann::json& error)
{
    const auto* object = plater.model().objects[object_index];
    instance_index = 0;
    plate_index = -1;
    if (!object || object->instances.empty()) {
        error = {{"success", false}, {"error_code", "OBJECT_INSTANCE_UNAVAILABLE"},
                 {"message", "The target object has no renderable instance."}};
        return false;
    }
    auto& plates = plater.get_partplate_list();
    if (params.contains("instance_index")) {
        if (!params["instance_index"].is_number_integer()) {
            error = {{"success", false}, {"error_code", "INVALID_OBJECT_INSTANCE"},
                     {"message", "instance_index must be an integer."}};
            return false;
        }
        instance_index = params["instance_index"].get<int>();
        if (instance_index < 0 || instance_index >= static_cast<int>(object->instances.size())) {
            error = {{"success", false}, {"error_code", "INVALID_OBJECT_INSTANCE"},
                     {"message", "The target object instance no longer exists."}};
            return false;
        }
        plate_index = plates.find_instance(object_index, instance_index);
        return true;
    }
    plate_index = plates.find_instance(object_index, 0);
    for (size_t i = 1; i < object->instances.size(); ++i) {
        if (plates.find_instance(object_index, static_cast<int>(i)) != plate_index) {
            error = {{"success", false}, {"error_code", "OBJECT_INSTANCE_AMBIGUOUS"},
                     {"message", "This object spans different plates. Specify an instance_index before analysis."}};
            return false;
        }
    }
    return true;
}

inline std::string SerializeEffectiveValue(const ConfigOption* option)
{
    if (!option) return {};
    if (const auto* vector = dynamic_cast<const ConfigOptionVectorBase*>(option)) {
        const auto values = vector->vserialize();
        for (size_t i = 0; i < values.size(); ++i)
            if (!vector->is_nil(i) && !values[i].empty()) return values[i];
        return {};
    }
    return option->serialize();
}

}}}} // namespace Slic3r::GUI::Bridge::ObjectTarget
