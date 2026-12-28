#include "SlicerBridge.hpp"
#include "SlicerBridgeObjectTarget.hpp"
#include "SlicerBridgeApplicabilityContract.hpp"
#include "slic3r/GUI/ConfigManipulation.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/ParamsPanel.hpp"
#include "libslic3r/LocalesUtils.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/print_manage/data/DataCenter.hpp"

#include <boost/log/trivial.hpp>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <unordered_set>
#include <unordered_map>
#include <vector>

using json = nlohmann::json;

namespace Slic3r {
namespace GUI {
namespace Bridge {

namespace {

constexpr const char* kFlushMultiplier = "flush_multiplier";

// The wiping dialog and slicer share the project value, regardless of selection.
json ApplyProjectFlushMultiplier(PresetBundle& bundle, Plater& plater, const json& value)
{
    auto* option = bundle.project_config.option<ConfigOptionFloat>(kFlushMultiplier);
    if (!option)
        throw std::runtime_error("option not found in project_config");

    CNumericLocalesSetter locales_setter;
    double multiplier;
    if (value.is_number()) {
        multiplier = value.get<double>();
    } else if (value.is_string()) {
        const auto text = value.get<std::string>();
        size_t parsed = 0;
        multiplier = std::stod(text, &parsed);
        if (parsed != text.size())
            throw std::invalid_argument("invalid multiplier");
    } else {
        throw std::invalid_argument("unsupported value type");
    }
    // Match WipingDialog and PresetBundle::load_flush_multiplier.
    if (!std::isfinite(multiplier) || multiplier < 0.0 || multiplier > 3.0)
        throw std::invalid_argument("multiplier must be in [0, 3]");

    const auto old_value = option->serialize();
    option->value = multiplier;
    bundle.save_flush_multiplier(*wxGetApp().app_config);
    bundle.export_selections(*wxGetApp().app_config);
    plater.update_project_dirty_from_presets();

    // The agent expects an acknowledgement even for an explicit same-value write.
    const auto new_value = option->serialize();
    BOOST_LOG_TRIVIAL(info) << "[SlicerBridge] flush_multiplier set via project_config: "
                            << old_value << " -> " << new_value;
    return {{"key", kFlushMultiplier}, {"scope", "global"}, {"old_value", old_value}, {"new_value", new_value}};
}

std::string ApplicabilityLabel(const std::string& key)
{
    const auto found = print_config_def.options.find(key);
    if (found != print_config_def.options.end() && !found->second.label.empty()) {
        const auto localized = _u8L(found->second.label.c_str());
        if (!localized.empty()) return localized;
    }
    return key;
}

json EvaluateConfigApplicability(const DynamicPrintConfig& effective_config, const json& patch,
                                bool is_global_config, bool allow_legacy_support_linkage)
{
    auto* bundle = wxGetApp().preset_bundle;
    if (!bundle || bundle->printers.get_edited_preset().printer_technology() != ptFFF)
        return {{"success", false}, {"error_code", "CONFIG_APPLICABILITY_CONTEXT_UNAVAILABLE"},
                {"message", "An active FFF printer configuration is required for parameter preflight."}};
    return Applicability::Evaluate(effective_config, patch, allow_legacy_support_linkage,
        [](DynamicPrintConfig& candidate, const std::string& key, const json& value) -> std::string {
            if (!print_config_def.has(key)) return "Unknown parameter key.";
            std::string serialized;
            if (value.is_number_float()) serialized = std::to_string(value.get<double>());
            else if (value.is_number_integer()) serialized = std::to_string(value.get<int>());
            else if (value.is_boolean()) serialized = value.get<bool>() ? "1" : "0";
            else if (value.is_string()) serialized = value.get<std::string>();
            else return "Expected a string, number or boolean parameter value.";
            DynamicPrintConfig parsed;
            parsed.set_deserialize_strict(key, serialized);
            const auto* option = parsed.option(key);
            if (!option) return "Parameter cannot be parsed as a native configuration option.";
            candidate.set_key_value(key, option->clone());
            return {};
        },
        [is_global_config](DynamicPrintConfig& candidate) {
            std::unordered_set<std::string> disabled;
            ConfigManipulation probe(
                []() {},
                [&disabled](const std::string& key, bool enabled, int) {
                    if (enabled) disabled.erase(key);
                    else disabled.insert(key);
                },
                [](const std::string&, bool) {},
                [](const std::string&, const boost::any&) {},
                nullptr, nullptr);
            // Only the temporary configuration and capture-only callbacks can
            // change here. Visibility is not an authorization signal.
            probe.toggle_print_fff_options(&candidate, is_global_config);
            return disabled;
        }, ApplicabilityLabel);
}

// Prepare every config on the UI thread before committing any live changes.
json ProcessA2APlan(const json& params, const json& capture, bool commit)
{
    const auto fail = [](const std::string& message, const std::string& code = "A2A_PLAN_INVALID") {
        return json{{"success", false}, {"error_code", code}, {"message", message}};
    };
    auto* plater = wxGetApp().plater();
    auto* bundle = wxGetApp().preset_bundle;
    if (!plater || !bundle || params.value("scope", std::string()) != "global" ||
        !params.contains("plate_index") || !params["plate_index"].is_number_integer() || !params.contains("a2a_snapshot"))
        return fail("A plate plan requires its original scene snapshot.");
    const int index = params["plate_index"].get<int>();
    if (index != plater->get_partplate_list().get_curr_plate_index() ||
        !capture.value("success", false) || capture.value("a2a_snapshot", json()) != params["a2a_snapshot"])
        return fail("The model, parameters, or current plate have changed. Please request a new recommendation.", "A2A_RECOMMENDATION_STALE");
    auto* plate = plater->get_partplate_list().get_plate(index);
    if (!plate) return fail("The target plate no longer exists.");
    const auto& snapshot = params["a2a_snapshot"];
    const auto& plan = params.at("a2a_plan");
    if (!plan.is_object() || plan.value("schema_version", std::string()) != "a2a_parameter_plan.v1" ||
        plan.size() != 3 || !plan.contains("global_parameters") || !plan["global_parameters"].is_object() ||
        !plan.contains("objects") || !plan["objects"].is_object() || plan["objects"].size() > 32)
        return fail("Invalid global/object parameter plan.");
    const auto& global = plan["global_parameters"];
    const auto& objects = plan["objects"];
    if (global.empty() && objects.empty()) return fail("No parameter changes were selected.");
    const auto valid_patch = [&](const json& patch, bool object) {
        if (!patch.is_object() || patch.size() > 25) return false;
        for (const auto& item : patch.items())
            if (!snapshot["global_parameters"].contains(item.key()) ||
                (object && item.key() == "prime_tower_enhance_type") ||
                !(item.value().is_string() || item.value().is_boolean() || item.value().is_number())) return false;
        return true;
    };
    if (!valid_patch(global, false)) return fail("Invalid global parameter keys or values.");
    DynamicPrintConfig before = bundle->full_config_secure();
    DynamicPrintConfig next_global = bundle->prints.get_edited_preset().config;
    json changes = json::array();
    const auto prepare = [&](const DynamicPrintConfig& effective, const json& patch,
                             bool is_global, DynamicPrintConfig& next, const std::string& instance_id) -> json {
        if (patch.empty()) return json();
        const auto check = EvaluateConfigApplicability(effective, patch, is_global, false);
        if (!check.value("success", false)) return check;
        if (!check["blocked_keys"].empty() || !check["invalid_keys"].empty()) {
            auto error = fail("Some parameters in the plan do not meet the prerequisites. Adjust the selected parameters or request a new recommendation.", "PARAM_NOT_MODIFIABLE");
            error["instance_id"] = instance_id; error["applicability"] = check;
            return error;
        }
        for (const auto& [key, value] : patch.items()) {
            const std::string text = value.is_string() ? value.get<std::string>() :
                value.is_boolean() ? (value.get<bool>() ? "1" : "0") : value.dump();
            next.set_deserialize_strict(key, text);
            json row = {{"key", key}, {"old_value", ObjectTarget::SerializeEffectiveValue(effective.option(key))},
                        {"new_value", ObjectTarget::SerializeEffectiveValue(next.option(key))},
                        {"scope", is_global ? "global" : "object"}};
            if (!is_global) {
                row["instance_id"] = instance_id;
                row["object_name"] = snapshot["objects"][instance_id].value("name", instance_id);
            }
            changes.push_back(std::move(row));
        }
        return json();
    };
    auto error = prepare(before, global, true, next_global, "");
    if (!error.is_null()) return error;
    DynamicPrintConfig after = bundle->full_config_secure();
    after.apply(next_global);
    after.apply(*plate->config());
    struct PreparedObject { ModelObject* object; DynamicPrintConfig config; json patch; };
    std::vector<PreparedObject> prepared;
    for (const auto& [instance_id, patch] : objects.items()) {
        if (!snapshot["objects"].contains(instance_id) || !valid_patch(patch, true) || patch.empty())
            return fail("Unknown object instance or invalid object parameter patch.");
        const auto& target = snapshot["objects"][instance_id];
        const auto uid = target.at("object_uid").get<std::string>();
        int oi = -1, ii = -1, pi = -1;
        json target_args = {{"object_uid", uid}, {"instance_index", target.at("instance_index")}};
        json target_error;
        if (!ObjectTarget::ResolveUID(plater->model(), target_args, oi, target_error) ||
            !ObjectTarget::ResolveInstance(*plater, oi, target_args, ii, pi, target_error)) return target_error;
        if (pi != index) return fail("Object instance is outside the analyzed plate.");
        auto* object = plater->model().objects[oi];
        if (std::to_string(object->instances[ii]->id().id) != target.at("instance_uid").get<std::string>())
            return fail("The object instance identity changed.");
        auto existing = std::find_if(prepared.begin(), prepared.end(),
            [object](const PreparedObject& item) { return item.object == object; });
        DynamicPrintConfig effective = after;
        DynamicPrintConfig next = existing == prepared.end() ? object->config.get() : existing->config;
        effective.apply(next);
        error = prepare(effective, patch, false, next, instance_id);
        if (!error.is_null()) return error;
        for (auto& row : changes)
            if (row.value("instance_id", std::string()) == instance_id)
                row["old_value"] = target["baseline"]["config"].at(row.at("key").get<std::string>());
        if (existing == prepared.end()) prepared.push_back({object, std::move(next), patch});
        else { existing->config = std::move(next); existing->patch.update(patch); }
    }
    json proof = {{"schema_version", "a2a_parameter_plan.v1"}, {"plate_index", index}, {"plan", plan}};
    if (!commit) return {{"success", true}, {"a2a_plan_validation", proof}};
    plater->take_snapshot("Apply AI global and object recommendation");
    bundle->prints.get_edited_preset().config = std::move(next_global);
    for (auto& item : prepared) item.object->config.assign_config(std::move(item.config));
    const auto recommend_id = params.value("recommend_id", std::string());
    if (!recommend_id.empty()) {
        const auto sequence = next_ai_recommendation_sequence();
        const auto accept = [&](ModelObject* object, const std::string& key, const ConfigOption* option) {
            if (option) object->ai_recommendation.accept(key,
                {option->serialize(), int(option->type()), recommend_id, sequence}, object->ai_recommendation_volume_ids());
        };
        for (auto* object : plater->model().objects) if (object) {
            for (const auto& item : global.items()) {
                if (object->config.has(item.key())) continue;
                bool plate_override = false;
                for (auto* target_plate : plater->get_partplate_list().get_plate_list()) {
                    if (!target_plate || !target_plate->config()->has(item.key())) continue;
                    const auto target_objects = target_plate->get_objects_on_this_plate();
                    if (std::find(target_objects.begin(), target_objects.end(), object) != target_objects.end()) {
                        plate_override = true;
                        break;
                    }
                }
                if (!plate_override)
                    accept(object, item.key(), bundle->prints.get_edited_preset().config.option(item.key()));
            }
        }
        for (const auto& item : prepared)
            for (const auto& entry : item.patch.items()) accept(item.object, entry.key(), item.object->config.option(entry.key()));
    }
    if (!global.empty()) {
        for (auto* target_plate : plater->get_partplate_list().get_plate_list())
            if (target_plate) target_plate->update_slice_result_valid_state(false);
        plater->on_config_change(bundle->full_config());
        if (auto* print_tab = wxGetApp().get_tab(Preset::TYPE_PRINT)) {
            print_tab->update_dirty();
            print_tab->reload_config();
            print_tab->update();
        }
    } else plate->update_slice_result_valid_state(false);
    plater->set_plater_dirty(true);
    plater->update();
    plater->update_project_dirty_from_presets();
    if (auto* object_list = wxGetApp().obj_list()) {
        for (const auto& item : prepared) object_list->object_config_options_changed({item.object, nullptr});
        object_list->update_selections();
        object_list->update_and_show_object_settings_item();
    }
    if (auto* panel = wxGetApp().params_panel()) {
        panel->notify_object_config_changed();
        if (global.empty() && !prepared.empty()) panel->switch_to_object_if_has_object_configs();
    }
    return {{"success", true}, {"scope", "global"}, {"plate_index", index},
            {"a2a_plan_validation", proof}, {"changes", changes}, {"applied_count", changes.size()},
            {"message", "Applied global and object parameters"}};
}

} // namespace

json SlicerBridge::DoGetPresets(const json& params)
{
    auto* bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return {{"success", false}, {"message", "PresetBundle not available"}};

    std::string type = params.value("type", "all");
    json result;
    result["success"] = true;
    result["message"] = "OK";

    auto serialize_collection = [](const PresetCollection& col) -> json {
        json arr = json::array();
        for (auto it = col.begin(); it != col.end(); ++it) {
            arr.push_back({
                {"name", it->name},
                {"is_visible", it->is_visible},
                {"is_default", it->is_default},
                {"is_system", it->is_system}
            });
        }
        return arr;
    };

    if (type == "all" || type == "print") {
        result["print_presets"]  = serialize_collection(bundle->prints);
        result["current_print"]  = bundle->prints.get_edited_preset().name;
    }
    if (type == "all" || type == "filament") {
        result["filament_presets"]  = serialize_collection(bundle->filaments);
        result["current_filament"]  = bundle->filaments.get_edited_preset().name;
    }
    if (type == "all" || type == "printer") {
        result["printer_presets"]  = serialize_collection(bundle->printers);
        result["current_printer"]  = bundle->printers.get_edited_preset().name;
    }

    return result;
}

json SlicerBridge::DoGetProject3mfContext(const json& params)
{
    (void) params;
    auto* bundle = wxGetApp().preset_bundle;
    auto* plater = wxGetApp().plater();
    if (!bundle || !plater)
        return {{"success", false}, {"message", "Creality Print project context is not available"}};

    // Match ConfigBase::save_to_json exactly so the Python packager receives
    // the same fully resolved project_settings.config that CP writes itself.
    // full_config_secure deliberately excludes credentials and other secrets.
    const DynamicPrintConfig config = bundle->full_config_secure(PresetBundle::ConfigPurpose::Project);
    json project_settings;
    project_settings["version"] = std::string(CREALITYPRINT_VERSION);
    project_settings["name"] = "project_settings";
    project_settings["from"] = "project";
    for (const std::string& key : config.keys()) {
        const ConfigOption* option = config.option(key);
        if (!option)
            continue;
        if (option->is_scalar()) {
            if (option->type() == coString && key != "bed_custom_texture" && key != "bed_custom_model") {
                const auto* string_option = dynamic_cast<const ConfigOptionString*>(option);
                if (string_option)
                    project_settings[key] = string_option->value;
            } else {
                project_settings[key] = option->serialize();
            }
        } else {
            const auto* vector_option = dynamic_cast<const ConfigOptionVectorBase*>(option);
            if (vector_option)
                project_settings[key] = vector_option->vserialize();
        }
    }

    json result;
    result["success"] = true;
    result["message"] = "OK";
    result["project_settings"] = std::move(project_settings);
    result["current_printer_preset"] = bundle->printers.get_edited_preset().name;
    result["current_print_preset"] = bundle->prints.get_edited_preset().name;
    result["current_filament_presets"] = bundle->filament_presets;
    result["extruder_colors"] = plater->get_extruder_colors_from_plater_config();
    result["application_version"] = std::string(CREALITYPRINT_VERSION);
    result["application_stage"] = std::string(PROJECT_VERSION_EXTRA);
    return result;
}

bool SlicerBridge::HasParameterDifferences(bool object_scope)
{
    const json result = DoGetParameterDifferences({{"scope", object_scope ? "object" : "global"}}, true);
    return result.value("success", false) && result.value("has_differences", false);
}

json SlicerBridge::DoGetParameterDifferences(const json& params, bool presence_only)
{
    auto* bundle = wxGetApp().preset_bundle;
    auto* plater = wxGetApp().plater();
    if (!bundle || !plater || plater->model().objects.empty())
        return {{"success", false}, {"error_code", "NO_MODEL"}, {"message", "Import a 3MF project first."}};

    const std::string scope = params.value("scope", std::string("global"));
    if (scope != "global" && scope != "object")
        return {{"success", false}, {"message", "Unsupported parameter scope."}};

    const auto& current = bundle->prints.get_edited_preset().config;
    DynamicPrintConfig baseline;
    DynamicPrintConfig actual;
    std::string baseline_name;
    std::string object_name;
    std::string object_id;
    if (scope == "object") {
        const auto& selection = plater->get_selection();
        const int index = selection.get_object_idx();
        const auto& objects = plater->model().objects;
        if (index < 0 || index >= static_cast<int>(objects.size()) || !objects[index])
            return {{"success", false}, {"error_code", "SELECT_ONE_OBJECT"}, {"message", "Select one object to explain its overrides."}};
        const auto* object = objects[index];
        object_name = object->name;
        object_id = std::to_string(object->id().id);
        baseline = current;
        // An object's inherited values include its plate's process overrides.
        const int instance = selection.get_instance_idx();
        if (instance < 0)
            return {{"success", false}, {"error_code", "SELECT_ONE_OBJECT"}, {"message", "Select one object instance to determine its plate baseline."}};
        if (instance >= 0) {
            auto& plates = plater->get_partplate_list();
            const int plate_index = plates.find_instance(index, instance);
            if (plate_index >= 0) {
                if (auto* plate = plates.get_plate(plate_index))
                    baseline.apply(*plate->config());
            }
        }
        baseline_name = "inherited_global_and_plate";
        // Only explicitly overridden object keys are considered, not every
        // difference in the inherited global process.
        actual.apply(object->config.get());
    } else {
        // Match the process panel's system/default-value indicator. Avoid
        // comparing against ConfigOptionDef's generic factory defaults.
        const Preset* parent = bundle->prints.get_selected_preset_parent();
        if (!parent)
            return {{"success", false}, {"error_code", "BASELINE_UNAVAILABLE"},
                    {"message", "The imported process preset has no available baseline."}};
        baseline = parent->config;
        baseline_name = parent->name;
        actual = current;
    }

    json parameters = json::array();
    json display = json::array();
    json panel_names; // Loaded only when an uncategorized difference needs a display name.
    size_t skipped = 0;
    for (const auto& key : actual.keys()) {
        // Exclude profile identities, paths, scripts and non-process settings.
        if (!current.has(key)) continue;
        const auto found = print_config_def.options.find(key);
        if (found == print_config_def.options.end()) continue;
        const auto& def = found->second;
        // Category is optional display metadata: valid process options such as
        // first-layer speed, acceleration and jerk leave it empty.
        if (def.label.empty() || def.mode == comDevelop || def.printer_technology == ptSLA)
            continue;
        const ConfigOption* from = baseline.option(key);
        const ConfigOption* to = actual.option(key);
        if (!from || !to || from->type() != to->type() || *from == *to) continue;

        const auto* from_vector = dynamic_cast<const ConfigOptionVectorBase*>(from);
        const auto* to_vector = dynamic_cast<const ConfigOptionVectorBase*>(to);
        const auto from_values = from_vector ? from_vector->vserialize() : std::vector<std::string>{from->serialize()};
        const auto to_values = to_vector ? to_vector->vserialize() : std::vector<std::string>{to->serialize()};
        if (from_values.empty() || to_values.empty()) { ++skipped; continue; }
        const auto type = static_cast<ConfigOptionType>(int(to->type()) & ~int(coVectorType));
        // Vector process values (e.g. per-nozzle speeds) are sent as individual
        // scalar entries. Index metadata stays local; arrays never reach API.
        for (size_t index = 0; index < to_values.size(); ++index) {
            const size_t from_index = std::min(index, from_values.size() - 1);
            if (to_vector && to_vector->is_nil(index)) continue; // inherited, not overridden
            if (from_vector && from_vector->is_nil(from_index)) { ++skipped; continue; }
            if (from_values[from_index] == to_values[index]) continue;
            std::string unit = def.sidetext;
            auto scalar = [&](std::string value) -> json {
                switch (type) {
                case coBool:
                    if (value == "1" || value == "true") return true;
                    if (value == "0" || value == "false") return false;
                    return nullptr;
                case coFloat:
                case coInt:
                case coPercent:
                case coFloatOrPercent: {
                    if (!value.empty() && value.back() == '%') value.pop_back();
                    json number = json::parse(value, nullptr, false);
                    if (number.is_discarded() || !number.is_number() || !std::isfinite(number.get<double>()))
                        return nullptr;
                    return number;
                }
                case coEnum: return value;
                case coString: return def.enum_values.empty() ? json(nullptr) : json(value);
                default: return nullptr;
                }
            };
            if (type == coFloatOrPercent) {
                const bool from_percent = !from_values[from_index].empty() && from_values[from_index].back() == '%';
                const bool to_percent = !to_values[index].empty() && to_values[index].back() == '%';
                if (from_percent != to_percent) { ++skipped; continue; }
                if (from_percent) unit = "%";
                else {
                    const size_t suffix = unit.find(" or %");
                    if (suffix != std::string::npos) unit.erase(suffix);
                }
            } else if (type == coPercent) unit = "%";
            else if (type == coBool || type == coEnum) unit.clear();
            const json default_value = scalar(from_values[from_index]);
            const json actual_value = scalar(to_values[index]);
            if (default_value.is_null() || actual_value.is_null()) { ++skipped; continue; }
            if (default_value == actual_value) continue;
            if (presence_only)
                return {{"success", true}, {"has_differences", true}};
            json parameter = {{"param_name_en", key}, {"default_value", default_value}, {"actual_value", actual_value}};
            const std::string leaf = _u8L((def.full_label.empty() ? def.label : def.full_label).c_str());
            std::string label = def.category.empty() ? leaf : _u8L(def.category.c_str()) + " / " + leaf;
            if (def.category.empty()) {
                // Short labels such as "Initial layer" occur under speed,
                // acceleration and jerk. Reuse the panel's display context,
                // without making the existence of a panel entry a filter.
                if (panel_names.is_null()) panel_names = BuildPanelNameMap();
                const auto panel = panel_names.find(key);
                if (panel != panel_names.end()) {
                    label.clear();
                    std::string previous;
                    for (const auto& segment : {panel->value("group_loc", std::string()),
                                                panel->value("line_loc", std::string()), leaf}) {
                        if (segment.empty() || segment == previous) continue;
                        if (!label.empty()) label += " / ";
                        label += segment;
                        previous = segment;
                    }
                }
            }
            // Send the canonical English key. Panel labels can be abbreviated
            // (e.g. "Outer wall"), so keep localized labels in display metadata
            // instead of introducing a conflicting Chinese lookup name.
            if (!unit.empty()) parameter["unit"] = unit;
            json display_item = {{"label", label}, {"value_index", to_vector ? int(index) : -1}};
            // Resolve enum text exactly like Choice::build in the process panel:
            // map the serialized value to enum_labels, then use CP's locale.
            // Keep raw enum values in the algorithm request; labels are UI-only.
            auto enum_label = [&](const std::string& value) -> std::string {
                const auto it = std::find(def.enum_values.begin(), def.enum_values.end(), value);
                if (it == def.enum_values.end()) return {};
                const size_t choice = size_t(it - def.enum_values.begin());
                if (choice >= def.enum_labels.size() || def.enum_labels[choice].empty()) return {};
                return _u8L(def.enum_labels[choice].c_str());
            };
            if (type == coEnum || type == coString) {
                const std::string from_label = enum_label(from_values[from_index]);
                const std::string to_label = enum_label(to_values[index]);
                if (!from_label.empty()) display_item["default_value_label"] = from_label;
                if (!to_label.empty()) display_item["actual_value_label"] = to_label;
            }
            display.push_back(std::move(display_item));
            parameters.push_back(std::move(parameter));
        }
    }
    if (presence_only)
        return {{"success", true}, {"has_differences", false}};
    json object_ids = json::array();
    for (const auto* object : plater->model().objects)
        if (object) object_ids.push_back(std::to_string(object->id().id));
    const wxString filename = plater->get_project_filename();
    // Only the display name crosses the WebView bridge, never a local path.
    const std::string source_name = into_u8(filename.AfterLast('\\').AfterLast('/'));
    return {{"success", true}, {"parameters", parameters}, {"scope", scope},
            {"source_name", source_name}, {"object_name", object_name},
            {"object_id", object_id}, {"project_object_ids", object_ids},
            {"baseline_name", baseline_name}, {"skipped_count", skipped}, {"display", display}};
}

json SlicerBridge::DoGetEditedConfig(const json& params)
{
    auto* bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return {{"success", false}, {"message", "PresetBundle not available"}};

    json result;
    result["success"] = true;
    result["message"] = "OK";

    const auto& print_cfg    = bundle->prints.get_edited_preset().config;
    const auto& filament_cfg = bundle->filaments.get_edited_preset().config;
    const auto& printer_cfg  = bundle->printers.get_edited_preset().config;

    // 获取当前选中对象的 per-object config（用于覆盖全局值）
    const ModelConfig* object_cfg = nullptr;
    const bool global_scope = params.value("scope", std::string()) == "global";
    if (global_scope) result["scope"] = "global";
    if (global_scope && params.contains("plate_index")) {
        auto* plater = wxGetApp().plater();
        if (!plater || !params["plate_index"].is_number_integer())
            return {{"success", false}, {"message", "Invalid target plate"}};
        const int index = params["plate_index"].get<int>();
        auto* plate = index >= 0 ? plater->get_partplate_list().get_plate(index) : nullptr;
        if (!plate) return {{"success", false}, {"message", "The target plate no longer exists"}};
        DynamicPrintConfig inherited = bundle->full_config_secure();
        result["config"] = json::object();
        result["plate_index"] = index;
        if (!params.contains("keys") || !params["keys"].is_array())
            return {{"success", false}, {"message", "Plate parameter reads require explicit keys"}};
        for (const auto& key : params["keys"]) {
            if (!key.is_string()) return {{"success", false}, {"message", "Invalid parameter key"}};
            const auto name = key.get<std::string>();
            const auto* option = name == kFlushMultiplier ? bundle->project_config.option(name) : inherited.option(name);
            result["config"][name] = ObjectTarget::SerializeEffectiveValue(option);
        }
        return result;
    }

    if (!global_scope && (params.value("scope", std::string()) == "object" || params.contains("object_uid"))) {
        auto* plater = wxGetApp().plater();
        if (!plater)
            return {{"success", false}, {"message", "Plater not available"}};
        int object_index = -1;
        int instance_index = -1;
        int plate_index = -1;
        json error;
        if (!ObjectTarget::ResolveUID(plater->model(), params, object_index, error) ||
            !ObjectTarget::ResolveInstance(*plater, object_index, params, instance_index, plate_index, error))
            return error;
        const auto* object = plater->model().objects[object_index];
        DynamicPrintConfig inherited = bundle->full_config_secure();
        if (plate_index >= 0) {
            if (auto* plate = plater->get_partplate_list().get_plate(plate_index))
                inherited.apply(*plate->config());
        }
        DynamicPrintConfig effective = inherited;
        effective.apply(object->config.get());
        result["scope"] = "object";
        result["object_uid"] = std::to_string(object->id().id);
        result["object_name"] = object->name;
        result["instance_index"] = instance_index;
        result["plate_index"] = plate_index;
        result["config"] = json::object();
        result["global_config"] = json::object();
        result["object_overrides"] = json::object();
        result["override_keys"] = json::array();
        std::vector<std::string> keys;
        if (params.contains("keys")) {
            if (!params["keys"].is_array())
                return {{"success", false}, {"error_code", "INVALID_CONFIG_KEYS"}, {"message", "keys must be an array of strings."}};
            for (const auto& key : params["keys"]) {
                if (!key.is_string())
                    return {{"success", false}, {"error_code", "INVALID_CONFIG_KEYS"}, {"message", "keys must be an array of strings."}};
                keys.push_back(key.get<std::string>());
            }
        } else {
            for (const auto& [key, def] : print_config_def.options) {
                if (!def.label.empty() && def.mode != comDevelop && def.printer_technology != ptSLA)
                    keys.push_back(key);
            }
        }
        for (const auto& key : keys) {
            // Ignore stale object values written by older clients.
            if (key == kFlushMultiplier) {
                const auto value = ObjectTarget::SerializeEffectiveValue(bundle->project_config.option(key));
                if (!value.empty()) {
                    result["config"][key] = value;
                    result["global_config"][key] = value;
                }
                continue;
            }
            const auto effective_value = ObjectTarget::SerializeEffectiveValue(effective.option(key));
            const auto inherited_value = ObjectTarget::SerializeEffectiveValue(inherited.option(key));
            if (!effective_value.empty()) result["config"][key] = effective_value;
            if (!inherited_value.empty()) result["global_config"][key] = inherited_value;
            if (const auto* override_value = object->config.option(key)) {
                result["object_overrides"][key] = override_value->serialize();
                result["override_keys"].push_back(key);
            }
        }
        return result;
    }
    if (auto* plater = wxGetApp().plater(); plater && !global_scope) {
        auto& selection = plater->get_selection();
        const int obj_idx = selection.get_object_idx();
        const auto& model = plater->model();
        if (obj_idx >= 0 && obj_idx < (int)model.objects.size() && model.objects[obj_idx]) {
            const auto& obj_config = model.objects[obj_idx]->config;
            if (!obj_config.empty())
                object_cfg = &obj_config;
        }
    }

    // get_opt: 优先从对象 per-object config 取，fallback 到全局 preset。
    // 推荐卡展示的是单个当前值；多喷头 vector 参数取第一个非 nil 项，
    // 避免返回整串 "200,200,..."，也避免首项为 nil 时被误判为缺失。
    auto serialize_current_value = [](const ConfigOption* opt) -> std::string {
        if (!opt)
            return "";
        if (const auto* vector_opt = dynamic_cast<const ConfigOptionVectorBase*>(opt)) {
            const auto values = vector_opt->vserialize();
            for (size_t index = 0; index < values.size(); ++index) {
                if (!vector_opt->is_nil(index) && !values[index].empty())
                    return values[index];
            }
            return "";
        }
        return opt->serialize();
    };

    auto get_opt = [&](const std::string& key) -> std::string {
        if (key == kFlushMultiplier)
            return serialize_current_value(bundle->project_config.option(key));
        if (object_cfg) {
            const ConfigOption* opt = object_cfg->option(key);
            if (opt) {
                const std::string value = serialize_current_value(opt);
                if (!value.empty())
                    return value;
            }
        }
        const ConfigOption* opt = print_cfg.option(key);
        if (!opt) opt = filament_cfg.option(key);
        if (!opt) opt = printer_cfg.option(key);
        return serialize_current_value(opt);
    };

    auto get_filament_opt = [&](const DynamicPrintConfig& cfg, const std::string& key) -> std::string {
        const ConfigOption* opt = cfg.option(key);
        return opt ? opt->serialize() : "";
    };

    // If caller specified keys, return only those
    if (params.contains("keys") && params["keys"].is_array()) {
        json values;
        for (const auto& k : params["keys"]) {
            const std::string key = k.get<std::string>();
            const std::string v = get_opt(key);
            if (!v.empty()) values[key] = v;
        }
        result["config"] = values;
        return result;
    }

    // Return all visible FFF options, including per-nozzle vector options such
    // as wall, infill, and support speeds. Filtering to scalar definitions here
    // made get_edited_config silently omit those current values, so recommendation
    // cards could not populate change.from or filter unchanged recommendations.
    for (const auto& [key, def] : print_config_def.options) {
        if (def.label.empty()) continue;
        {
            auto is_blank = [](const std::string& s) {
                return s.find_first_not_of(" \t\r\n") == std::string::npos;
            };
            if (is_blank(def.label)) continue;
        }
        if (def.printer_technology == ptSLA) continue;
        if (def.mode == comDevelop) continue;
        const std::string v = get_opt(key);
        if (!v.empty()) result["print"][key] = v;
    }

    const std::vector<std::string> filament_keys = {
        "nozzle_temperature", "nozzle_temperature_initial_layer",
        "bed_temperature", "bed_temperature_initial_layer",
        "filament_flow_ratio", "fan_min_speed", "fan_max_speed"
    };
    for (const auto& k : filament_keys) {
        const std::string v = get_filament_opt(filament_cfg, k);
        if (!v.empty()) result["filament"][k] = v;
    }

    result["printer"]["printer_model"]  = get_filament_opt(printer_cfg, "printer_model");
    result["printer"]["nozzle_diameter"] = get_filament_opt(printer_cfg, "nozzle_diameter");

    return result;
}

json SlicerBridge::DoSelectPreset(const json& params)
{
    std::string type = params.value("type", "");
    std::string name = params.value("name", "");

    if (type.empty() || name.empty())
        return {{"success", false}, {"message", "type and name are required"}};

    auto* tab = wxGetApp().get_tab(
        type == "print"    ? Preset::TYPE_PRINT
      : type == "filament" ? Preset::TYPE_FILAMENT
      : type == "printer"  ? Preset::TYPE_PRINTER
                           : Preset::TYPE_INVALID);
    if (!tab)
        return {{"success", false}, {"message", "Invalid preset type: " + type}};

    tab->select_preset(name);
    return {{"success", true}, {"message", "Preset selected"},
            {"type", type}, {"name", name}};
}

json SlicerBridge::DoApplyConfig(const json& params)
{
    if (params.is_object() && params.contains("a2a_plan"))
        return ProcessA2APlan(params, DoCaptureA2ARecommendationInput({{"protocol", "a2a"}, {"scope", "global"},
            {"include_images", false}, {"plate_index", params.value("plate_index", -1)}}), true);
    auto* plater = wxGetApp().plater();
    if (!plater)
        return {{"success", false}, {"message", "Plater not available"}};

    auto* bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return {{"success", false}, {"message", "PresetBundle not available"}};

    if (params.is_object() && params.contains("a2a_snapshot")) {
        json capture_args = {{"protocol", "a2a"}, {"scope", params.value("scope", std::string("global"))},
                             {"include_images", false}};
        for (const auto* key : {"object_uid", "instance_index", "plate_index"})
            if (params.contains(key)) capture_args[key] = params[key];
        const auto current = DoCaptureA2ARecommendationInput(capture_args);
        if (!current.value("success", false) || current.value("a2a_snapshot", json()) != params["a2a_snapshot"])
            return {{"success", false}, {"error_code", "A2A_RECOMMENDATION_STALE"},
                    {"message", "The model, plate or parameters changed. Generate a new recommendation."}};
    }
    if (params.is_object() && params.value("scope", std::string()) == "global" && params.contains("plate_index")) {
        json converted = params;
        json patch = json::object();
        for (const auto& [key, value] : params.items())
            if (key != "scope" && key != "plate_index" && key != "a2a_snapshot" &&
                key != "recommend_id" && key != "request_id") patch[key] = value;
        converted["a2a_plan"] = {{"schema_version", "a2a_parameter_plan.v1"},
                                 {"global_parameters", patch}, {"objects", json::object()}};
        return ProcessA2APlan(converted, DoCaptureA2ARecommendationInput({{"protocol", "a2a"}, {"scope", "global"},
            {"include_images", false}, {"plate_index", params.value("plate_index", -1)}}), true);
    }

    // Compat: LLM sometimes calls with {"parameter": "key", "value": val}
    // instead of the expected {"key": val} flat form. Detect and convert.
    json resolved_params = params;
    if (params.is_object() && params.contains("parameter") && params.contains("value")) {
        const auto& param_val = params["parameter"];
        if (param_val.is_string()) {
            const std::string key = param_val.get<std::string>();
            // Build a corrected flat object with just the one key-value pair,
            // preserving any extra fields (e.g. request_id) that aren't "parameter"/"value".
            resolved_params = json::object();
            for (auto& [k, v] : params.items()) {
                if (k != "parameter" && k != "value")
                    resolved_params[k] = v;
            }
            resolved_params[key] = params["value"];
            BOOST_LOG_TRIVIAL(info)
                << "[SlicerBridge] DoApplyConfig: converted {parameter,value} format"
                << " key=" << key;
        }
    }
    // Also handle array form: [{"parameter": "k", "value": v}, ...]
    else if (params.is_array()) {
        resolved_params = json::object();
        for (const auto& item : params) {
            if (item.is_object() && item.contains("parameter") && item.contains("value")) {
                const auto& pv = item["parameter"];
                if (pv.is_string())
                    resolved_params[pv.get<std::string>()] = item["value"];
            }
        }
    }

    // Meta fields that may ride along in the tool-call args but must never be
    // treated as slicer config keys. The SAgent native dispatcher no longer
    // injects workflow_id/request_id for this immediate bridge path (fixed at the
    // source), but we keep a defensive filter here so any other caller (WebSocket /
    // HTTP direct bridge calls) can't reintroduce spurious "Unknown config key"
    // warnings. "scope"/"object_name" are consumed above; "parameter"/"value"/
    // "patch" are handled by the arg-shape normalization.
    static const std::unordered_set<std::string> kMetaKeys = {
        "scope", "object_name", "object_uid", "request_id", "workflow_id", "workflowId",
        "parameter", "value", "patch", "recommend_id", "instance_index", "reset_keys",
        "expected_values", "expected_overrides", "a2a_snapshot"
    };

    json proposed_patch = json::object();
    for (const auto& [key, value] : resolved_params.items())
        if (!kMetaKeys.count(key)) proposed_patch[key] = value;
    const bool flush_only = proposed_patch.size() == 1 && proposed_patch.contains(kFlushMultiplier) &&
                            (!resolved_params.contains("reset_keys") || resolved_params["reset_keys"].empty());

    // Resolve the target before evaluating parameter linkage, so object overrides
    // and the target plate's process settings are part of the effective baseline.
    const std::string scope_val = resolved_params.value("scope", "");
    const std::string object_name_val = resolved_params.value("object_name", "");
    const bool explicit_uid = resolved_params.contains("object_uid");
    auto* model = &plater->model();
    ModelObject* target_object = nullptr;
    int target_object_index = -1;
    int target_instance_index = -1;
    int target_plate_index = -1;
    if (explicit_uid) {
        if (scope_val == "global")
            return {{"success", false}, {"error_code", "INVALID_OBJECT_SCOPE"},
                    {"message", "object_uid cannot be used with global scope."}};
        json error;
        if (!ObjectTarget::ResolveUID(*model, resolved_params, target_object_index, error) ||
            !ObjectTarget::ResolveInstance(*plater, target_object_index, resolved_params,
                                          target_instance_index, target_plate_index, error))
            return error;
        target_object = model->objects[target_object_index];
    } else if (!flush_only && scope_val != "global") {
        if (!object_name_val.empty()) {
            for (size_t i = 0; i < model->objects.size(); ++i) {
                if (model->objects[i] && model->objects[i]->name == object_name_val) {
                    target_object_index = static_cast<int>(i);
                    break;
                }
            }
        }
        if (target_object_index < 0)
            target_object_index = plater->get_selection().get_object_idx();
        if (target_object_index >= 0 && target_object_index < static_cast<int>(model->objects.size())) {
            target_object = model->objects[target_object_index];
            if (target_object) {
                json instance_params = json::object();
                const int selected_instance = plater->get_selection().get_object_idx() == target_object_index
                    ? plater->get_selection().get_instance_idx() : -1;
                if (selected_instance >= 0) instance_params["instance_index"] = selected_instance;
                json error;
                if (!ObjectTarget::ResolveInstance(*plater, target_object_index, instance_params,
                                                  target_instance_index, target_plate_index, error))
                    return error;
            }
        }
    }
    const bool apply_to_object = target_object != nullptr;
    if (!flush_only && scope_val == "object" && !target_object)
        return {{"success", false}, {"error_code", "RECOMMENDATION_OBJECT_NOT_FOUND"},
                {"message", "No target object is available for object parameters."}};

    DynamicPrintConfig inherited_config = bundle->full_config();
    if (apply_to_object && target_plate_index >= 0) {
        if (auto* plate = plater->get_partplate_list().get_plate(target_plate_index))
            inherited_config.apply(*plate->config());
    }
    std::vector<std::string> reset_keys;
    if (resolved_params.contains("reset_keys")) {
        if (!explicit_uid || !apply_to_object || !resolved_params["reset_keys"].is_array())
            return {{"success", false}, {"error_code", "INVALID_RESET_KEYS"},
                    {"message", "reset_keys requires an explicit object_uid and an array of process keys."}};
        std::unordered_set<std::string> seen_reset_keys;
        for (const auto& key_json : resolved_params["reset_keys"]) {
            if (!key_json.is_string())
                return {{"success", false}, {"error_code", "INVALID_RESET_KEYS"}, {"message", "reset_keys must contain strings."}};
            const auto key = key_json.get<std::string>();
            if (kMetaKeys.count(key) || !print_config_def.has(key) ||
                !bundle->prints.get_edited_preset().config.has(key) || resolved_params.contains(key))
                return {{"success", false}, {"error_code", "INVALID_RESET_KEYS"},
                        {"message", "Only process overrides can be reset, and a key cannot be set and reset together."}, {"key", key}};
            if (seen_reset_keys.insert(key).second) reset_keys.push_back(key);
        }
    }

    // Check the caller's proof on the UI thread immediately before mutation.
    // A model may have changed between the recommendation/read and this callback.
    if (resolved_params.contains("expected_values") || resolved_params.contains("expected_overrides")) {
        if (!explicit_uid || !apply_to_object)
            return {{"success", false}, {"error_code", "INVALID_OBJECT_PROOF"},
                    {"message", "Object parameter proofs require an explicit object_uid."}};
        DynamicPrintConfig current_effective = inherited_config;
        current_effective.apply(target_object->config.get());
        json error;
        if (!ObjectTarget::ValidateProof(resolved_params,
                [&](const std::string& key) {
                    return ObjectTarget::SerializeEffectiveValue(key == kFlushMultiplier
                        ? bundle->project_config.option(key) : current_effective.option(key));
                },
                [&](const std::string& key) {
                    const auto* actual = key == kFlushMultiplier ? nullptr : target_object->config.option(key);
                    return json{{"exists", actual != nullptr}, {"value", actual ? json(actual->serialize()) : json(nullptr)}};
                }, error))
            return error;
    }

    DynamicPrintConfig effective_config = inherited_config;
    if (apply_to_object) effective_config.apply(target_object->config.get());
    for (const auto& key : reset_keys) {
        if (const auto* inherited_value = inherited_config.option(key))
            effective_config.set_key_value(key, inherited_value->clone());
        else
            effective_config.erase(key);
    }
    const json applicability = EvaluateConfigApplicability(effective_config, proposed_patch,
                                                          flush_only || !apply_to_object, true);
    if (!applicability.value("success", false)) return applicability;
    // Preserve legacy per-item warnings for invalid apply values. Recommendation
    // callers enforce the stricter read-only applicability partition beforehand.
    std::unordered_set<std::string> disabled_keys;
    for (const auto& item : applicability["blocked_keys"])
        disabled_keys.insert(item["key"].get<std::string>());
    auto is_field_editable = [&](const std::string& key) -> bool {
        return disabled_keys.find(key) == disabled_keys.end();
    };

    // Keys that were rejected because their UI field is currently non-editable
    // (linkage-disabled). Tracked separately so we can fail the whole call with a
    // clear "not modifiable" message instead of returning a success card. Each
    // entry is an object {key, label} where label is the localized display name.
    json blocked_keys = json::array();

    // Helper: localized display name for a config key (falls back to the key).
    // Used only for the PARAM_NOT_MODIFIABLE message; the apply_config change
    // rows carry no label — the frontend resolves display names from its own
    // multilingual parameterLabels map (single source of truth for UI naming).
    auto display_label_for = [&](const std::string& key) -> std::string {
        auto it = print_config_def.options.find(key);
        if (it != print_config_def.options.end() && !it->second.label.empty()) {
            const std::string localized = _u8L(it->second.label.c_str());
            if (!localized.empty())
                return localized;
        }
        return key;
    };

    // Helper: record a key rejected as non-editable, capturing its display label
    // so the agent can build a friendly "can't modify <name> yet" message.
    auto record_blocked = [&](const std::string& key) {
        blocked_keys.push_back({{"key", key}, {"label", display_label_for(key)}});
    };

    // Helper: build a "not modifiable" message listing the blocked display names.
    auto build_blocked_message = [](const json& keys) -> std::string {
        std::string list;
        for (const auto& entry : keys) {
            std::string name;
            if (entry.is_object())
                name = entry.value("label", entry.value("key", std::string()));
            else if (entry.is_string())
                name = entry.get<std::string>();
            if (name.empty()) continue;
            if (!list.empty()) list += "、";
            list += name;
        }
        return format(_u8L("\"%1%\" cannot be modified for now, likely because a prerequisite option isn't enabled"), list);
    };

    // Get mutable references to edited preset configs
    auto& print_cfg    = bundle->prints.get_edited_preset().config;
    auto& filament_cfg = bundle->filaments.get_edited_preset().config;
    auto& printer_cfg  = bundle->printers.get_edited_preset().config;

    // Helper: get current value from the appropriate preset config
    auto get_current_value = [&](const std::string& key) -> std::string {
        const ConfigOption* opt = print_cfg.option(key);
        if (!opt) opt = filament_cfg.option(key);
        if (!opt) opt = printer_cfg.option(key);
        return opt ? opt->serialize() : "";
    };

    // Helper: find which config owns this key and apply the value
    auto apply_to_preset = [&](const std::string& key, const std::string& str_val) -> bool {
        // Try to deserialize into a temp config to validate
        DynamicPrintConfig tmp;
        tmp.set_deserialize_strict(key, str_val);  // throws on error
        const ConfigOption* new_opt = tmp.option(key);
        if (!new_opt) return false;

        // Write directly to the appropriate preset edited config
        if (print_cfg.option(key))
            print_cfg.set_key_value(key, new_opt->clone());
        else if (filament_cfg.option(key))
            filament_cfg.set_key_value(key, new_opt->clone());
        else if (printer_cfg.option(key))
            printer_cfg.set_key_value(key, new_opt->clone());
        else {
            // Key exists in print_config_def but not in any current preset;
            // add to print config as default
            print_cfg.set_key_value(key, new_opt->clone());
        }
        return true;
    };

    int applied = 0;
    json changes = json::array();
    json warnings = json::array();
    const std::string recommend_id = resolved_params.contains("recommend_id") && resolved_params["recommend_id"].is_string()
        ? resolved_params["recommend_id"].get<std::string>() : std::string();
    const uint64_t apply_seq = recommend_id.empty() ? 0 : next_ai_recommendation_sequence();
    std::map<std::string, AIRecommendationValue> accepted_recommendations;
    // Include same-value applications, but never rejected/unsupported request entries.
    auto accept_recommendation = [&](const std::string& key, const ConfigOption* option) {
        if (recommend_id.empty() || !option) return;
        try {
            accepted_recommendations[key] = {option->serialize(), int(option->type()), recommend_id, apply_seq};
        } catch (...) { BOOST_LOG_TRIVIAL(warning) << "[AIRecommendation] cannot capture applied key " << key; }
    };
    auto bind_recommendation = [&](ModelObject* object, bool global) {
        if (!object || accepted_recommendations.empty()) return;
        try {
            auto& baseline = object->ai_recommendation;
            for (const auto& [key, value] : accepted_recommendations) {
                // A global edit does not apply through an existing object/plate override.
                bool plate_override = false;
                if (global && key != kFlushMultiplier) {
                    if (object->config.has(key)) continue;
                    for (auto* plate : plater->get_partplate_list().get_plate_list()) {
                        const auto objects = plate->get_objects_on_this_plate();
                        if (std::find(objects.begin(), objects.end(), object) != objects.end() && plate->config()->has(key))
                            plate_override = true;
                    }
                }
                if (!plate_override) baseline.accept(key, value, object->ai_recommendation_volume_ids());
            }
        } catch (...) { BOOST_LOG_TRIVIAL(warning) << "[AIRecommendation] cannot save applied baseline"; }
    };

    // Consume the project key only after the whole request and object proof have passed validation.
    // The remaining parameters keep their original scope, including in a mixed request.
    if (auto it = resolved_params.find(kFlushMultiplier); it != resolved_params.end()) {
        if (!is_field_editable(kFlushMultiplier)) {
            record_blocked(kFlushMultiplier);
        } else {
            try {
                changes.push_back(ApplyProjectFlushMultiplier(*bundle, *plater, *it));
                ++applied;
                accept_recommendation(kFlushMultiplier, bundle->project_config.option(kFlushMultiplier));
            } catch (const std::exception& e) {
                // Do not apply the rest of a mixed request if the project value is invalid.
                return {{"success", false}, {"message", std::string("Failed to set flush_multiplier: ") + e.what()}};
            }
        }
        resolved_params.erase(it);
    }

    if (apply_to_object && !flush_only) {
        const auto project_changes = changes.size();
        if (project_changes && !accepted_recommendations.empty()) {
            for (auto* object : model->objects) bind_recommendation(object, true);
            accepted_recommendations.clear();
        }
        BOOST_LOG_TRIVIAL(info)
            << "[SlicerBridge] DoApplyConfig per-object:"
            << " target=" << (target_object ? target_object->name : "(null)")
            << " object_count=" << (model ? (int)model->objects.size() : -1);

        if (!target_object)
            return {{"success", false}, {"message", "Target object not found for per-object config"}};

        // Model undo restores object config and attribution together. Global preset edits
        // retain their existing undo behavior; do not create a metadata-only undo command.
        std::unique_ptr<Plater::TakeSnapshot> recommendation_snapshot;
        if (explicit_uid || !recommend_id.empty() || !reset_keys.empty())
            recommendation_snapshot = std::make_unique<Plater::TakeSnapshot>(plater, std::string("Apply Recommended Parameters"));
        json before_overrides = json::object();
        auto capture_before_override = [&](const std::string& key) {
            const auto* before = target_object->config.option(key);
            before_overrides[key] = {{"exists", before != nullptr},
                                     {"value", before ? json(before->serialize()) : json(nullptr)}};
        };
        // Removing a validated override is allowed even when its inherited field
        // is disabled; it restores that field's existing native inheritance.
        for (const auto& key : reset_keys) {
            capture_before_override(key);
            const auto* before = target_object->config.option(key);
            if (!before) continue;
            const std::string old_value = ObjectTarget::SerializeEffectiveValue(before);
            const std::string new_value = ObjectTarget::SerializeEffectiveValue(inherited_config.option(key));
            target_object->config.erase(key);
            target_object->ai_recommendation.values.erase(key);
            if (target_object->ai_recommendation.values.empty())
                target_object->ai_recommendation = AIRecommendationBaseline();
            changes.push_back({{"key", key}, {"old_value", old_value}, {"new_value", new_value},
                               {"override_removed", true}});
            ++applied;
        }

        for (auto& [key, value] : resolved_params.items()) {
            if (kMetaKeys.count(key)) continue;
            if (!print_config_def.has(key)) {
                warnings.push_back("Unknown config key: " + key);
                continue;
            }
            if (!is_field_editable(key)) {
                record_blocked(key);
                continue;
            }

            try {
                std::string str_val;
                if (value.is_number_float())
                    str_val = std::to_string(value.get<double>());
                else if (value.is_number_integer())
                    str_val = std::to_string(value.get<int>());
                else if (value.is_string())
                    str_val = value.get<std::string>();
                else if (value.is_boolean())
                    str_val = value.get<bool>() ? "1" : "0";
                else
                    continue;

                // Get old value from object config, fallback to preset
                std::string old_val;
                {
                    const ConfigOption* old_opt = target_object->config.option(key);
                    if (old_opt)
                        old_val = old_opt->serialize();
                    else if (const auto* inherited_value = inherited_config.option(key))
                        old_val = inherited_value->serialize();
                }

                DynamicPrintConfig tmp;
                tmp.set_deserialize_strict(key, str_val);
                const ConfigOption* new_opt = tmp.option(key);
                if (!new_opt) continue;

                const bool had_override = target_object->config.has(key);
                capture_before_override(key);
                target_object->config.set_key_value(key, new_opt->clone());
                std::string new_val = target_object->config.option(key)->serialize();
                accept_recommendation(key, target_object->config.option(key));

                if (new_val != old_val || !had_override) {
                    changes.push_back({{"key", key}, {"old_value", old_val}, {"new_value", new_val}});
                    ++applied;
                }
            } catch (const std::exception& e) {
                warnings.push_back("Failed to set " + key + ": " + e.what());
            } catch (...) {
                warnings.push_back("Failed to set " + key);
            }
        }

        bind_recommendation(target_object, false);
        if (project_changes)
            plater->on_config_change(bundle->full_config());
        if (changes.size() > project_changes) {
            wxGetApp().obj_list()->object_config_options_changed({target_object, nullptr});
            wxGetApp().plater()->update();
            // 刷新参数面板，使 UI 立即显示新的对象参数
            wxGetApp().obj_list()->update_and_show_object_settings_item();
            if (auto* pp = wxGetApp().params_panel()) {
                pp->notify_object_config_changed();
                pp->switch_to_object_if_has_object_configs();
            }
        }

        if (changes.empty() && !accepted_recommendations.empty())
            plater->update(); // Refresh attribution through Print::apply even for same-value applications.

        // If every requested key was rejected as non-editable and nothing was
        // applied, fail the call so the agent replies in natural language
        // ("this parameter can't be modified") instead of rendering a success card.
        if (changes.empty() && !blocked_keys.empty()) {
            return {
                {"success", false},
                {"code", "PARAM_NOT_MODIFIABLE"},
                {"message", build_blocked_message(blocked_keys)},
                {"blocked_keys", blocked_keys},
                {"scope", "object"}
            };
        }

        json result;
        result["success"] = true;
        result["message"] = changes.empty()
            ? _u8L("Config already up to date")
            : format(_u8L("%1% config keys applied"), applied);
        result["changes"] = changes;
        result["scope"] = "object";
        result["object_uid"] = std::to_string(target_object->id().id);
        result["object_name"] = target_object->name;
        result["instance_index"] = target_instance_index;
        result["plate_index"] = target_plate_index;
        result["before_overrides"] = std::move(before_overrides);
        if (!blocked_keys.empty())
            result["blocked_keys"] = blocked_keys;
        if (!warnings.empty())
            result["warnings"] = warnings;
        return result;
    }

    for (auto& [key, value] : resolved_params.items()) {
        // Skip meta fields (workflow_id / request_id / scope ...) that ride along
        // in the args but are not slicer config keys.
        if (kMetaKeys.count(key)) continue;
        // Validate key exists in print_config_def
        if (!print_config_def.has(key)) {
            warnings.push_back("Unknown config key: " + key);
            continue;
        }
        // Block writes to fields that are currently disabled/greyed out in the UI,
        // surfacing a clear warning instead of silently applying an invisible change.
        if (!is_field_editable(key)) {
            record_blocked(key);
            continue;
        }

        std::string old_val = get_current_value(key);

        try {
            std::string str_val;
            if (value.is_number_float())
                str_val = std::to_string(value.get<double>());
            else if (value.is_number_integer())
                str_val = std::to_string(value.get<int>());
            else if (value.is_string())
                str_val = value.get<std::string>();
            else if (value.is_boolean())
                str_val = value.get<bool>() ? "1" : "0";

            const bool applied_to_preset = apply_to_preset(key, str_val);
            if (applied_to_preset) {
                try {
                    DynamicPrintConfig accepted;
                    accepted.set_deserialize_strict(key, get_current_value(key));
                    accept_recommendation(key, accepted.option(key));
                } catch (...) { BOOST_LOG_TRIVIAL(warning) << "[AIRecommendation] cannot capture preset key " << key; }
            }

            std::string new_val = get_current_value(key);
            if (new_val != old_val) {
                changes.push_back({{"key", key}, {"old_value", old_val}, {"new_value", new_val}});
                ++applied;
            }
        } catch (const std::exception& e) {
            warnings.push_back("Failed to set " + key + ": " + e.what());
            BOOST_LOG_TRIVIAL(warning) << "[SlicerBridge] Failed to set config key: " << key << " - " << e.what();
        } catch (...) {
            warnings.push_back("Failed to set " + key);
            BOOST_LOG_TRIVIAL(warning) << "[SlicerBridge] Failed to set config key: " << key;
        }
    }

    // ---- Smart support linkage ----
    {
        bool has_enable_support = resolved_params.contains("enable_support");
        bool has_support_type   = resolved_params.contains("support_type");

        if (has_enable_support && !has_support_type) {
            const auto& val = resolved_params["enable_support"];
            bool enabling = false;
            if (val.is_boolean()) enabling = val.get<bool>();
            else if (val.is_number_integer()) enabling = val.get<int>() != 0;
            else if (val.is_string()) enabling = (val.get<std::string>() == "1" || val.get<std::string>() == "true");

            if (enabling) {
                // When enabling support, always ensure support_type is normal(auto)
                std::string old_type = get_current_value("support_type");
                try {
                    apply_to_preset("support_type", "normal(auto)");
                    std::string new_type = get_current_value("support_type");
                    if (new_type != old_type)
                        changes.push_back({{"key", "support_type"}, {"old_value", old_type}, {"new_value", new_type}});
                } catch (...) {}
            }
        }

        if (has_support_type && !has_enable_support) {
            std::string old_enable = get_current_value("enable_support");
            if (old_enable != "1") {
                try {
                    apply_to_preset("enable_support", "1");
                    changes.push_back({{"key", "enable_support"}, {"old_value", old_enable}, {"new_value", std::string("1")}});
                } catch (...) {}
            }
        }
    }

    // If every requested key was rejected as non-editable and nothing was
    // applied, fail the call so the agent replies in natural language
    // ("this parameter can't be modified") instead of rendering a success card.
    if (changes.empty() && !blocked_keys.empty()) {
        return {
            {"success", false},
            {"code", "PARAM_NOT_MODIFIABLE"},
            {"message", build_blocked_message(blocked_keys)},
            {"blocked_keys", blocked_keys}
        };
    }

    if (model)
        for (auto* object : model->objects) bind_recommendation(object, true);
    if (changes.empty() && !accepted_recommendations.empty())
        plater->update();

    // Notify plater with full config (same approach as UI code)
    if (!changes.empty()) {
        plater->on_config_change(bundle->full_config());

        // Refresh the professional Print settings Tab so the parameter panel's
        // field enable/disable linkage (toggle_options) reflects the new values.
        // Without this, changing e.g. "enable_support" from the AI side leaves the
        // dependent support fields greyed out until the user manually re-toggles it.
        if (auto* print_tab = wxGetApp().get_tab(Preset::TYPE_PRINT)) {
            print_tab->update_dirty();
            print_tab->reload_config();
            print_tab->update();
        }
    }

    json result;
    result["success"] = true;
    result["message"] = changes.empty()
        ? _u8L("Config already up to date")
        : format(_u8L("%1% config keys applied"), changes.size());
    result["changes"] = changes;
    if (flush_only) result["scope"] = "global";
    if (!blocked_keys.empty())
        result["blocked_keys"] = blocked_keys;
    if (!warnings.empty())
        result["warnings"] = warnings;
    return result;
}

json SlicerBridge::BuildPanelNameMap(std::unordered_map<std::string, std::string>* process_pages)
{
    // key -> { group_en, group_loc, line_loc }
    //
    // Translation note: optgroup titles are created with the L(...) macro, which
    // is only a *marker* for xgettext and returns the ENGLISH original at runtime;
    // the actual translation happens at display time. So og->title holds English
    // and must be translated here via _u8L. Line labels, by contrast, are built
    // with Line(label) → label(_(label)), i.e. already translated — do not
    // re-translate them.
    json map = json::object();

    auto harvest_tab = [&](Preset::Type type) {
        Tab* tab = wxGetApp().get_tab(type);
        if (!tab) return;
        for (const auto& page : tab->get_pages()) {
            if (!page) continue;
            const std::string page_name = page->title().utf8_string();
            for (const auto& og : page->m_optgroups) {
                if (!og) continue;
                const std::string group_en  = og->title.utf8_string();
                const std::string group_loc = _u8L(og->title);
                for (const Line& line : og->get_lines()) {
                    if (line.is_separator()) continue;
                    const auto& opts = line.get_options();
                    // A line label only adds meaning when the line bundles
                    // multiple options (otherwise it duplicates the option name).
                    const bool line_adds_context = opts.size() > 1 && !line.label.IsEmpty();
                    for (const auto& opt : opts) {
                        // Indexed controls share one schema key but keep their individual labels.
                        if (process_pages && type == Preset::TYPE_PRINT && !page_name.empty())
                            process_pages->try_emplace(opt.opt.opt_key, page_name);
                        const std::string& k = opt.opt_id;
                        if (k.empty() || map.contains(k)) continue;
                        json entry;
                        entry["group_en"]  = group_en;
                        entry["group_loc"] = group_loc;
                        if (line_adds_context)
                            entry["line_loc"] = line.label.utf8_string();
                        map[k] = std::move(entry);
                    }
                }
            }
        }
    };
    harvest_tab(Preset::TYPE_PRINT);
    harvest_tab(Preset::TYPE_FILAMENT);
    harvest_tab(Preset::TYPE_PRINTER);
    return map;
}

json SlicerBridge::BuildConfigSchemaArray()
{
    auto type_to_string = [](ConfigOptionType t) -> std::string {
        switch (t) {
            case coFloat:
            case coFloats:          return "float";
            case coInt:
            case coInts:            return "int";
            case coBool:
            case coBools:           return "bool";
            case coString:
            case coStrings:         return "string";
            case coPercent:
            case coPercents:        return "percent";
            case coFloatOrPercent:
            case coFloatsOrPercents:return "float_or_percent";
            case coEnum:
            case coEnums:           return "enum";
            case coPoint:
            case coPoints:          return "point";
            default:                return "other";
        }
    };

    // Authoritative parameter classification (bug 17390): the AI assistant may
    // only modify *process* parameters. Filament/printer parameters are exported
    // with param_class so the agent can reject AI edits to them (and steer the
    // user to the professional mode) instead of mis-mapping them onto the closest
    // process key. The classification sets come straight from the preset schema —
    // no hand-maintained tables.
    auto build_key_set = [](const std::vector<std::string>& keys) {
        return std::unordered_set<std::string>(keys.begin(), keys.end());
    };
    const std::unordered_set<std::string> filament_keys = build_key_set(Preset::filament_options());
    const std::unordered_set<std::string> printer_keys  = build_key_set(Preset::printer_options());
    auto classify_param = [&](const std::string& key) -> std::string {
        if (filament_keys.count(key)) return "filament";
        if (printer_keys.count(key))  return "printer";
        return "process";
    };

    // Build an authoritative display-name map from the professional-panel layout.
    //
    // A parameter's user-facing name lives in the GUI layout (Tab → Page →
    // OptionsGroup → Line), NOT in ConfigOptionDef. E.g. bridge_speed's def.label
    // is just "External"; the meaningful name comes from its optgroup ("桥接" /
    // Bridge) and, when a line groups several options, the per-option label.
    //
    // Recover each parameter's real user-facing group/line name (e.g. "线宽",
    // "桥接") from the professional-panel layout — this lives in the GUI layout,
    // not in ConfigOptionDef.
    std::unordered_map<std::string, std::string> process_pages;
    const json panel_names = BuildPanelNameMap(&process_pages);

    json options_arr = json::array();

    for (const auto& [key, def] : print_config_def.options) {
        // Skip only genuinely non-editable vector/coordinate types (points).
        // NOTE: per-extruder scalars (e.g. pressure_advance, nozzle_temperature,
        // nozzle_diameter) are stored as ConfigOptionFloats/Ints vectors and would
        // be dropped by a blanket !is_scalar() filter — yet the agent must know them
        // to reject AI edits. Keep them; exclude only point/points containers.
        if (def.type == coPoint || def.type == coPoints) continue;
        if (def.label.empty()) continue;
        // Skip SLA/internal params whose label or category is whitespace-only
        {
            auto is_blank = [](const std::string& s) {
                return s.find_first_not_of(" \t\r\n") == std::string::npos;
            };
            if (is_blank(def.label)) continue;
        }
        // Only expose FFF (or technology-agnostic) parameters — skip SLA-only params
        if (def.printer_technology == ptSLA) continue;
        // Skip hidden/expert-only options that are not user-facing
        if (def.mode == comDevelop) continue;

        json item;
        item["key"]      = key;

        // Build a disambiguated "<group> / <leaf>" name from the professional
        // panel — exactly what the user sees and says ("线宽 / 外墙",
        // "桥接 / 外部"). English and localized are built symmetrically so they
        // never mix languages.
        //   panel group + line  → group + line label   (multi-option line)
        //   panel group + def   → group + this option's own label
        //   no panel entry      → category + def label  → def label (fallback)
        const std::string def_leaf_en  =
            !def.full_label.empty() ? def.full_label : def.label;
        const std::string def_leaf_loc = _u8L(def.label.c_str());

        auto compose = [](const std::string& group, const std::string& leaf) -> std::string {
            if (group.empty()) return leaf;
            if (leaf.empty() || leaf == group) return group;
            return group + " / " + leaf;
        };

        // Join non-empty segments with " / ", skipping duplicates/empties.
        auto join_path = [](std::initializer_list<std::string> segs) -> std::string {
            std::string out;
            for (const std::string& s : segs) {
                if (s.empty()) continue;
                if (!out.empty()) {
                    // Avoid immediate duplicate segments (e.g. group == line).
                    const std::string tail = " / " + s;
                    if (out == s || (out.size() >= tail.size() &&
                                     out.compare(out.size() - tail.size(), tail.size(), tail) == 0))
                        continue;
                    out += " / ";
                }
                out += s;
            }
            return out;
        };

        std::string label_en;
        std::string label_loc;
        auto pn_it = panel_names.find(key);
        if (pn_it != panel_names.end() && !pn_it->value("group_loc", std::string()).empty()) {
            const json& pn = *pn_it;
            const std::string group_en  = pn.value("group_en", std::string());
            const std::string group_loc = pn.value("group_loc", std::string());
            const std::string line_loc  = pn.value("line_loc", std::string());
            // Full hierarchy as shown in the professional panel:
            //   optgroup / line / option   e.g. "悬垂速度 / 桥接 / 内部"
            // The line segment only appears for multi-option lines (single-option
            // lines duplicate the option name, so line_loc is empty there) →
            //   "线宽 / 外墙"  (two segments)
            label_loc = join_path({group_loc, line_loc, def_leaf_loc});
            // English has no per-line string, so it degrades to group / option.
            label_en = join_path({group_en, def_leaf_en});
        } else if (!def.category.empty()) {
            // Not on any panel: fall back to category for some grouping context.
            label_en  = compose(def.category, def_leaf_en);
            label_loc = compose(_u8L(def.category.c_str()), def_leaf_loc);
        } else {
            label_en  = def_leaf_en;
            label_loc = def_leaf_loc;
        }

        item["label"] = label_en;
        if (!label_loc.empty() && label_loc != label_en)
            item["label_localized"] = label_loc;

        item["type"]     = type_to_string(def.type);
        const auto param_class = classify_param(key);
        item["param_class"] = param_class;
        // Native object menus also use def.category for visibility. Group AI rows by the process page.
        const auto page = process_pages.find(key);
        if (param_class == "process" && page != process_pages.end())
            item["category"] = page->second;
        else
            item["category"] = def.category.empty() ? "Other" : def.category;
        if (!def.tooltip.empty())
            item["tooltip"] = def.tooltip;
        if (!def.sidetext.empty())
            item["unit"] = def.sidetext;
        if (def.min != INT_MIN)
            item["min"] = def.min;
        if (def.max != INT_MAX)
            item["max"] = def.max;

        // For enums, include protocol values plus English and active-locale labels.
        // Consumers map labels back to values by array index, keeping the schema
        // as the single source of truth for localized enum input.
        if (!def.enum_values.empty()) {
            item["enum_values"] = def.enum_values;
            if (!def.enum_labels.empty()) {
                item["enum_labels"] = def.enum_labels;
                json localized_labels = json::array();
                for (const std::string& label : def.enum_labels)
                    localized_labels.push_back(_u8L(label.c_str()));
                item["enum_labels_localized"] = std::move(localized_labels);
            }
        }

        // Include default value if available.
        //
        // IMPORTANT: enum option types (coEnum / coEnums) must NOT be serialized
        // here. Their serialize() dereferences an internal `keys_map` pointer that
        // is only populated when the option is created via load_option_from_archive
        // — the ConfigOptionDef::default_value objects are constructed without it,
        // so `keys_map` is null and serialize() causes an access violation (a
        // hardware/SEH fault, which try/catch(...) does NOT catch under the default
        // /EHsc model). Instead we recover the default from enum_values using the
        // stored integer index, which lives safely in the ConfigOptionInt(s) base.
        if (def.default_value) {
            const ConfigOptionType t = def.default_value->type();
            if (t == coEnum || t == coEnums) {
                // Recover the enum index without touching the (null) keys_map.
                // coEnum is a scalar (getInt); coEnums is an int vector (get_at).
                int idx = -1;
                try {
                    if (t == coEnum) {
                        idx = def.default_value->getInt();
                    } else {
                        // coEnums derives from ConfigOptionInts (int vector); the
                        // type() check above guarantees the runtime type, so a
                        // static_cast is safe and avoids RTTI/dynamic_cast issues.
                        const auto* ev =
                            static_cast<const ConfigOptionInts*>(def.default_value.get());
                        if (!ev->values.empty())
                            idx = ev->values.front();
                    }
                } catch (...) {
                    idx = -1;
                }
                if (idx >= 0 && idx < static_cast<int>(def.enum_values.size()))
                    item["default"] = def.enum_values[idx];
            } else {
                // Non-enum scalars/vectors serialize safely (nullable vectors emit
                // "nil" tokens rather than crashing).
                item["default"] = def.default_value->serialize();
            }
        }

        options_arr.push_back(std::move(item));
    }

    // Sort for a stable, human-readable layout: group by param_class
    // (process → filament → printer). The output stays a single flat array —
    // consumers only read fields, not order — but the file is far easier to
    // scan/diff with each class in its own contiguous block.
    auto class_rank = [](const std::string& c) -> int {
        if (c == "process")  return 0;
        if (c == "filament") return 1;
        if (c == "printer")  return 2;
        return 3;
    };
    // Within the process block, order categories by the professional-panel tabs:
    // 质量 → 强度 → 速度 → 支撑 → 材料 → 其他. Categories not in this list sort
    // after the named ones (rank 100), then alphabetically. filament/printer
    // blocks fall back to plain alphabetical category order.
    auto category_rank = [](const std::string& cat) -> int {
        if (cat == "Quality")  return 0;
        if (cat == "Strength") return 1;
        if (cat == "Speed")    return 2;
        if (cat == "Support")  return 3;
        if (cat == "Multimaterial" || cat == "Material") return 4;
        if (cat == "Other" || cat == "Others") return 5;
        return 100;
    };
    std::sort(options_arr.begin(), options_arr.end(),
              [&](const json& a, const json& b) {
        const std::string cls_a = a.value("param_class", "process");
        const std::string cls_b = b.value("param_class", "process");
        const int ra = class_rank(cls_a);
        const int rb = class_rank(cls_b);
        if (ra != rb) return ra < rb;

        const std::string ca = a.value("category", "");
        const std::string cb = b.value("category", "");
        // Business-ordered categories for the process block; alphabetical elsewhere.
        if (cls_a == "process") {
            const int cra = category_rank(ca);
            const int crb = category_rank(cb);
            if (cra != crb) return cra < crb;
        }
        if (ca != cb) return ca < cb;
        return a.value("key", "") < b.value("key", "");
    });

    return options_arr;
}

bool SlicerBridge::ExportConfigSchemaToFile(const std::string& utf8_path,
                                            std::string* out_message)
{
    try {
        json schema = BuildConfigSchemaArray();
        std::ofstream ofs(utf8_path, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            if (out_message)
                *out_message = "failed to open file for writing: " + utf8_path;
            return false;
        }
        ofs << schema.dump(2);
        ofs.close();
        if (!ofs) {
            if (out_message)
                *out_message = "write error while flushing: " + utf8_path;
            return false;
        }
        if (out_message)
            *out_message = std::to_string(schema.size()) + " options written to " + utf8_path;
        return true;
    } catch (const std::exception& e) {
        if (out_message)
            *out_message = std::string("exception: ") + e.what();
        return false;
    } catch (...) {
        if (out_message)
            *out_message = "unknown exception while exporting config schema";
        return false;
    }
}

json SlicerBridge::DoGetConfigOptions(const json& params)
{
    // Both native bridge and tool callers can correlate every success/failure.
    const auto finish = [&](json result) {
        if (params.is_object() && params.contains("request_id")) result["request_id"] = params["request_id"];
        return result;
    };
    try {
        if (params.is_object() && params.contains("a2a_plan"))
            return finish(ProcessA2APlan(params, DoCaptureA2ARecommendationInput({{"protocol", "a2a"}, {"scope", "global"},
                {"include_images", false}, {"plate_index", params.value("plate_index", -1)}}), false));
        if (!params.is_object())
            return finish({{"success", false}, {"error_code", "INVALID_CONFIG_OPTIONS_ARGS"},
                           {"message", "get_config_options expects an object."}});
        if (params.contains("proposed_patch")) {
            const auto& patch = params["proposed_patch"];
            if (!patch.is_object())
                return finish({{"success", false}, {"error_code", "INVALID_PROPOSED_PATCH"},
                               {"message", "proposed_patch must be an object of parameter values."}});
            if (params.contains("scope") && !params["scope"].is_string())
                return finish({{"success", false}, {"error_code", "INVALID_CONFIG_SCOPE"},
                               {"message", "scope must be global or object."}});
            const std::string scope = params.value("scope", std::string("global"));
            if (scope != "global" && scope != "object")
                return finish({{"success", false}, {"error_code", "INVALID_CONFIG_SCOPE"},
                               {"message", "scope must be global or object."}});
            if (scope == "global" && (params.contains("object_uid") || params.contains("instance_index")))
                return finish({{"success", false}, {"error_code", "INVALID_OBJECT_SCOPE"},
                               {"message", "Object identity cannot be used with global scope."}});
            auto* bundle = wxGetApp().preset_bundle;
            if (!bundle)
                return finish({{"success", false}, {"error_code", "CONFIG_APPLICABILITY_CONTEXT_UNAVAILABLE"},
                               {"message", "PresetBundle is not available for parameter preflight."}});
            DynamicPrintConfig effective = bundle->full_config();
            json applicability = {{"version", 1}, {"scope", scope}};
            if (scope == "global" && params.contains("plate_index")) {
                auto* plater = wxGetApp().plater();
                if (!plater || !params["plate_index"].is_number_integer())
                    return finish({{"success", false}, {"message", "Invalid target plate"}});
                const int index = params["plate_index"].get<int>();
                auto* plate = index >= 0 ? plater->get_partplate_list().get_plate(index) : nullptr;
                if (!plate) return finish({{"success", false}, {"message", "The target plate no longer exists"}});
                // The plate is analysis provenance; global preflight uses the process preset.
                applicability["plate_index"] = index;
            }

            if (scope == "object") {
                auto* plater = wxGetApp().plater();
                if (!plater)
                    return finish({{"success", false}, {"error_code", "CONFIG_APPLICABILITY_CONTEXT_UNAVAILABLE"},
                                   {"message", "Plater is not available for object parameter preflight."}});
                int object_index = -1, instance_index = -1, plate_index = -1;
                json error;
                if (!ObjectTarget::ResolveUID(plater->model(), params, object_index, error) ||
                    !ObjectTarget::ResolveInstance(*plater, object_index, params, instance_index, plate_index, error))
                    return finish(error);
                const auto* object = plater->model().objects[object_index];
                if (plate_index >= 0) {
                    auto* plate = plater->get_partplate_list().get_plate(plate_index);
                    if (!plate)
                        return finish({{"success", false}, {"error_code", "CONFIG_APPLICABILITY_CONTEXT_UNAVAILABLE"},
                                       {"message", "The target object's plate configuration is unavailable."}});
                    effective.apply(*plate->config());
                }
                effective.apply(object->config.get());
                applicability["object_uid"] = std::to_string(object->id().id);
                applicability["instance_index"] = instance_index;
                applicability["plate_index"] = plate_index;
            }
            // The evaluator owns a copy. No selection, live option, snapshot,
            // recommendation sequence or dirty state is touched by preflight.
            const auto evaluation = EvaluateConfigApplicability(effective, patch, scope == "global", false);
            if (!evaluation.value("success", false)) return finish(evaluation);
            for (const auto* field : {"valid_keys", "blocked_keys", "invalid_keys"})
                applicability[field] = evaluation[field];
            // Avoid sending/replacing the entire UI metadata cache on each check.
            return finish({{"success", true}, {"applicability", applicability}});
        }

        const std::string filter_category = params.value("category", std::string());
        json options_arr = BuildConfigSchemaArray();
        if (!filter_category.empty()) {
            json filtered = json::array();
            for (auto& item : options_arr) {
                if (item.value("category", "") == filter_category)
                    filtered.push_back(std::move(item));
            }
            options_arr = std::move(filtered);
        }
        return finish({{"success", true},
                       {"message", std::to_string(options_arr.size()) + " config options"},
                       {"options", options_arr}});
    } catch (const std::exception& e) {
        return finish({{"success", false}, {"error_code", "CONFIG_APPLICABILITY_FAILED"},
                       {"message", std::string("Unable to read config options: ") + e.what()}});
    } catch (...) {
        return finish({{"success", false}, {"error_code", "CONFIG_APPLICABILITY_FAILED"},
                       {"message", "Unable to read config options."}});
    }
}


} // namespace Bridge
} // namespace GUI
} // namespace Slic3r

