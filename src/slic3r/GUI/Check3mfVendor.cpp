#include "Check3mfVendor.hpp"
#include <list>
#include <thread>
#include <algorithm>
#include <cmath>
#include <locale>
#include <sstream>
#include <boost/log/core.hpp>
#include <boost/algorithm/string/join.hpp>
#include "I18N.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "ParamsPanel.hpp"
#include "Tab.hpp"
#include "libslic3r/common_header/common_header.h"
#include "libslic3r/Format/3mf.hpp"
#include "PrinterPresetConfig.hpp"
#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/FlushVolCalc.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/ModelInstance.hpp"
#include "libslic3r/ModelVolume.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintBase.hpp"
#include "PartPlate.hpp"
#include "slic3r/Utils/TestHelper.hpp"

namespace Slic3r {
namespace GUI {

Check3mfVendor::Check3mfVendor() {}
Check3mfVendor* Check3mfVendor::getInstance()
{
    static Check3mfVendor instance;
    return &instance;
}

void Check3mfVendor::updateCurPrinterType() {
    const Preset& preset = wxGetApp().preset_bundle->printers.get_selected_preset();
    m_isCurPrinterProject = preset.is_project_embedded;
}

bool Check3mfVendor::check(const std::string& fileName, const std::string& printerSettingId, BusyCursor* busy, bool prompt_for_printer)
{
    m_isCreality3mf = is_3mf_from_vendor(fileName, ThreeMFVendor::Creality);
    if (!m_isCreality3mf) {
        m_bNeedSelectPrinterPreset = false;
        m_new_config_loaded.clear();
        m_process_config.clear();
        m_defaultProcess.clear();
        if (!prompt_for_printer)
            return false;

        if (busy != nullptr)
            busy->reset();
        ChoosePresetDlg dlg((wxWindow*)wxGetApp().mainframe, printerSettingId, m_isCurPrinterProject);
        const int answer = Test::confirm_import_printer ? wxID_OK : dlg.ShowModal();
        if (busy != nullptr)
            busy->set();
        // DPIDialog returns 0 when unattended tests suppress the dialog.
        // Use the preselected printer only if the dialog resolved a real preset.
        const bool use_default = answer == 0 && !dlg.m_printerPresetName.empty();
        if (answer != wxID_OK && !use_default)
            throw CanceledException();
        m_bNeedSelectPrinterPreset = true;
        m_printerPresetName = dlg.m_printerPresetName;
        m_printerPresetIdx = dlg.m_printerPresetIdx;
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
                                   << ": confirmed third-party 3mf printer preset=" << m_printerPresetName
                                   << ", combo_index=" << m_printerPresetIdx;
    }
    return m_isCreality3mf;
}

// Resolve the confirmed local printer before import callbacks can save a generic
// project default as its history. Match the plate choices in SidebarPrinter.
static BedType import_bed_type(PresetBundle &bundle, Preset &printer)
{
    const auto *vendor = bundle.printers.get_preset_with_vendor_profile(printer).vendor;
    const bool bbl = vendor && vendor->id == "BBL";
    const bool creality = vendor && (vendor->id == "Creality" || vendor->id == "SPARKX");
    if (wxGetApp().app_config && (bbl || printer.config.opt_bool("support_multi_bed_types"))) {
        const auto saved = wxGetApp().app_config->get_printer_setting(printer.name, "curr_bed_type");
        for (int id = btPC; id < btCount; ++id) {
            if (saved == std::to_string(id) && id != (creality ? btEP : btER))
                return static_cast<BedType>(id);
        }
    }
    return printer.get_default_bed_type(&bundle);
}

bool Check3mfVendor::get3mfConfig(const DynamicPrintConfig& config_loaded, DynamicPrintConfig& new_config_loaded)
{
    bool bRet = false;
    m_new_config_loaded.clear();
    m_process_config.clear();
    m_defaultProcess.clear();
    do {
        bool isCurSelectedPrinter = wxGetApp().preset_bundle->printers.get_selected_preset_name() == m_printerPresetName;
        
        Preset* printerPreset = wxGetApp().preset_bundle->printers.find_preset(m_printerPresetName);
        if (printerPreset == nullptr) {
            break;
        }
        std::string vendor;
        if (printerPreset->is_system) {
            if (printerPreset->vendor == nullptr) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " vendor null for system printer preset=" << printerPreset->name << " tid=" << std::this_thread::get_id();
                if (auto core = boost::log::core::get())
                    core->flush();
                vendor = "Creality";
            } else {
                vendor = printerPreset->vendor->id;
            }
        } else {
            Preset* parentPreset = wxGetApp().preset_bundle->printers.find_preset(printerPreset->inherits());
            if (parentPreset != nullptr) {
                if (parentPreset->vendor == nullptr) {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " vendor null for parent printer preset=" << parentPreset->name << " child=" << printerPreset->name << " tid=" << std::this_thread::get_id();
                    if (auto core = boost::log::core::get())
                        core->flush();
                    vendor = "Creality";
                } else {
                    vendor = parentPreset->vendor->id;
                }
            } else {
                vendor = "Creality";
            }
        }
        for (auto iter = printerPreset->config.cbegin(); iter != printerPreset->config.cend(); ++iter) {
            new_config_loaded.optptr(iter->first, true)->set(iter->second.get());
        }
        // Use a named option to avoid taking address of a temporary ConfigOptionString.
        ConfigOptionString printer_settings_id_opt(m_printerPresetName);
        new_config_loaded.optptr("printer_settings_id", true)->set(&printer_settings_id_opt);

        std::string defaultFilament = "";
        //if (isCurSelectedPrinter) {
        //    defaultFilament = wxGetApp().preset_bundle->filaments.get_selected_preset_name();
        //} else 
        {
            ConfigOptionStrings* optFilaments = new_config_loaded.option<ConfigOptionStrings>("default_filament_profile", false);
            if (optFilaments != nullptr) {
                auto values = optFilaments->vserialize();
                if (!values.empty()) {
                    defaultFilament = values.front();
                } else {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " default_filament_profile empty for printer preset=" << printerPreset->name << " tid=" << std::this_thread::get_id();
                    if (auto core = boost::log::core::get())
                        core->flush();
                }
            }
        }
        Preset* filamentPreset = wxGetApp().preset_bundle->filaments.find_preset(defaultFilament);
        if (filamentPreset == nullptr) {
            for (auto preset : wxGetApp().preset_bundle->filaments.get_presets()) {
                if (!preset.is_visible)
                    continue;
                const ConfigOptionStrings* compatible_printers = preset.config.opt<ConfigOptionStrings>("compatible_printers");
                if (compatible_printers) {
                    for (auto value : compatible_printers->values) {
                        if (value == (printerPreset->is_system ? m_printerPresetName : printerPreset->name)) {
                            filamentPreset = wxGetApp().preset_bundle->filaments.find_preset(preset.name);
                            break;
                        }
                    }
                }
                if (filamentPreset != nullptr) {
                    break;
                }
            }
            if (filamentPreset == nullptr) {
                filamentPreset = wxGetApp().preset_bundle->filaments.find_preset("Default Filament");
                if (filamentPreset == nullptr)
                    break;
            }
        }
        for (auto iter = filamentPreset->config.cbegin(); iter != filamentPreset->config.cend(); ++iter) {
            new_config_loaded.optptr(iter->first, true)->set(iter->second.get());
        }
        std::vector<std::pair<std::string,std::string>>   vtPrinterDefaultMaterials;
        wxGetApp().printerPresetConfig->getPrinterDefaultMaterials(vendor, printerPreset->is_system?m_printerPresetName:printerPreset->name, vtPrinterDefaultMaterials);
        //std::sort(vtPrinterDefaultMaterials.begin(), vtPrinterDefaultMaterials.end());
        ConfigOptionStrings* optFilamentsDefault = new_config_loaded.option<ConfigOptionStrings>("default_filament_profile", false);
        const ConfigOptionStrings* filament_settings_id = config_loaded.opt<ConfigOptionStrings>("filament_settings_id");
        if (optFilamentsDefault != nullptr && filament_settings_id != nullptr)
        {
            ConfigOptionStrings* new_filament_settings_id = new_config_loaded.opt<ConfigOptionStrings>("filament_settings_id", true);
            new_filament_settings_id->set(filament_settings_id);
            const ConfigOptionStrings* filament_type = config_loaded.opt<ConfigOptionStrings>("filament_type");
            for (size_t i = 0; i < new_filament_settings_id->values.size(); ++i) {
                auto& item = new_filament_settings_id->values[i];
                if (filament_type != nullptr && i < filament_type->values.size()) {
                    std::string filamentValue;
                    for (auto& item2 : vtPrinterDefaultMaterials) {
                        if (item2.second == filament_type->values[i]) {
                            if (item2.first.find("@") != std::string::npos) {
                                filamentValue = item2.first;
                            } else {
                                filamentValue = item2.first + " @" + (printerPreset->is_system ? m_printerPresetName : printerPreset->name);
                            }
                            break;
                        }
                    }
                    if (filamentValue.empty()) {
                        if (vtPrinterDefaultMaterials.empty()) {
                            filamentValue = filamentPreset->name;
                        } else {
                            Preset* filamentPreset2 = nullptr;
                            for (auto preset : wxGetApp().preset_bundle->filaments.get_presets()) {
                                //if (!preset.is_visible)
                                //    continue;
                                const ConfigOptionStrings* compatible_printers = preset.config.opt<ConfigOptionStrings>("compatible_printers");
                                if (compatible_printers) {
                                    for (auto value : compatible_printers->values) {
                                        if (value == (printerPreset->is_system ? m_printerPresetName : printerPreset->name)) {
                                            const ConfigOptionStrings* filament_type2 = preset.config.opt<ConfigOptionStrings>("filament_type");
                                            if (filament_type2 != nullptr && filament_type2->values[0] == filament_type->values[i]) {
                                                filamentPreset2 = wxGetApp().preset_bundle->filaments.find_preset(preset.name);
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (filamentPreset2 != nullptr) {
                                    break;
                                }
                            }
                            if (filamentPreset2 != nullptr) {
                                filamentValue = filamentPreset2->name;
                            } else {
                                filamentValue = optFilamentsDefault->values[0];
                                if (filamentValue.find("@") == std::string::npos) {
                                    filamentValue = filamentValue + " @" +
                                                    (printerPreset->is_system ? m_printerPresetName : printerPreset->name);
                                }
                            }
                        }
                    }
                    item = filamentValue;
                } else {
                    item = optFilamentsDefault->values[0];
                }
            }
        }
        const ConfigOptionStrings* filament_colour = config_loaded.opt<ConfigOptionStrings>("filament_colour");
        if (filament_colour != nullptr) {
            new_config_loaded.opt<ConfigOptionStrings>("filament_colour", true)->set(filament_colour);
        }
        const ConfigOptionFloats* filament_diameter = config_loaded.opt<ConfigOptionFloats>("filament_diameter");
        if (filament_diameter != nullptr) {
            new_config_loaded.opt<ConfigOptionFloats>("filament_diameter", true)->set(filament_diameter);
        }

        std::string defaultProcess = "";
        if (isCurSelectedPrinter) {
            defaultProcess = wxGetApp().preset_bundle->prints.get_selected_preset_name();
        } else {
            ConfigOptionString* optProcess = new_config_loaded.option<ConfigOptionString>("default_print_profile", false);
            if (optProcess != nullptr) {
                defaultProcess = optProcess->value;
            }
        }
        m_defaultProcess = defaultProcess;
        Preset* processPreset = wxGetApp().preset_bundle->prints.find_preset(defaultProcess);
        if (processPreset == nullptr) {
            for (auto preset : wxGetApp().preset_bundle->prints.get_presets()) {
                if (!preset.is_visible)
                    continue;
                const ConfigOptionStrings* compatible_printers = preset.config.opt<ConfigOptionStrings>("compatible_printers");
                if (compatible_printers) {
                    for (auto value : compatible_printers->values) {
                        if (value == (printerPreset->is_system ? m_printerPresetName : printerPreset->name)) {
                            processPreset = wxGetApp().preset_bundle->prints.find_preset(preset.name);
                            break;
                        }
                    }
                }
                if (processPreset != nullptr) {
                    break;
                }
            }
            if (processPreset == nullptr) {
                processPreset = wxGetApp().preset_bundle->prints.find_preset("Default Setting");
                if (processPreset == nullptr)
                    break;
            }
        }
        const ConfigOptionStrings* different_settings_to_system = config_loaded.opt<ConfigOptionStrings>("different_settings_to_system");
        std::set<std::string> setDiff;
        if (different_settings_to_system != nullptr) {
            for (auto item : different_settings_to_system->values) {
                std::vector<std::string> vtDiff;
                boost::split(vtDiff, item, boost::is_any_of(";"));
                setDiff.insert(vtDiff.begin(), vtDiff.end());
            }
        }
        bool has_enable_support_diff = false;
        for (auto iter = processPreset->config.cbegin(); iter != processPreset->config.cend(); ++iter) {
            auto opt = config_loaded.optptr(iter->first);
            if (opt != nullptr) {
                if (iter->second->type() == opt->type()) {
                    if (setDiff.find(iter->first) != setDiff.end()) {
                        new_config_loaded.optptr(iter->first, true)->set(opt);
                        m_process_config.optptr(iter->first, true)->set(opt);
                        if (iter->first == "enable_support") {
                            has_enable_support_diff = true;
                            auto support_type_opt   = config_loaded.optptr("support_type");
                            if (support_type_opt != nullptr) {
                                new_config_loaded.optptr("support_type", true)->set(support_type_opt);
                                m_process_config.optptr("support_type", true)->set(support_type_opt);
                            }
                        }
                    } else {
                        if (has_enable_support_diff && iter->first == "support_type")
                            continue;
                        new_config_loaded.optptr(iter->first, true)->set(iter->second.get());
                        m_process_config.optptr(iter->first, true)->set(iter->second.get());
                    }
                }
            } else {
                new_config_loaded.optptr(iter->first, true)->set(iter->second.get());
                m_process_config.optptr(iter->first, true)->set(iter->second.get());
            }
        }
        ConfigOptionString print_settings_id_opt(processPreset->name);
        new_config_loaded.optptr("print_settings_id", true)->set(&print_settings_id_opt);

        bRet = true;
        new_config_loaded.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(
            import_bed_type(*wxGetApp().preset_bundle, *printerPreset)));
        m_new_config_loaded = new_config_loaded;
    } while (0);
    return bRet;
}

namespace {

// Only options with the same printing semantics on both machines belong to the imported process.
bool portable_process_key(const std::string &key)
{
    static const std::set<std::string> keys {
        "layer_height", "initial_layer_print_height", "wall_generator", "wall_loops", "detect_thin_wall",
        "min_feature_size", "min_bead_width", "top_shell_layers", "bottom_shell_layers", "top_shell_thickness",
        "bottom_shell_thickness", "top_surface_pattern", "bottom_surface_pattern", "top_surface_density",
        "sparse_infill_density", "sparse_infill_pattern", "skeleton_infill_density", "minimum_skeleton_infill_density",
        "skin_infill_density", "infill_direction", "enable_support", "support_type", "support_style",
        "support_critical_regions_only", "support_on_build_plate_only", "support_threshold_angle",
        "support_interface_top_layers", "support_interface_bottom_layers", "support_interface_spacing",
        "support_top_z_distance", "support_bottom_z_distance", "support_object_xy_distance", "support_base_pattern",
        "support_base_pattern_spacing", "brim_type", "brim_width", "brim_object_gap", "xy_hole_compensation",
        "outer_wall_speed", "inner_wall_speed", "sparse_infill_speed", "internal_solid_infill_speed",
        "top_surface_speed", "gap_infill_speed", "spiral_mode", "print_sequence"
    };
    return keys.count(key) != 0;
}

bool portable_process_range(const ConfigOption &option, const ConfigOptionDef &definition,
                            const DynamicPrintConfig &printer)
{
    auto in_range = [&](double value) {
        return std::isfinite(value) && value >= definition.min && value <= definition.max;
    };
    if (const auto *value = dynamic_cast<const ConfigOptionFloat *>(&option)) {
        if (!in_range(value->value))
            return false;
        if (definition.opt_key == "layer_height" || definition.opt_key == "initial_layer_print_height") {
            const auto *diameters = printer.option<ConfigOptionFloats>("nozzle_diameter");
            if (diameters && !diameters->empty())
                return std::any_of(diameters->values.begin(), diameters->values.end(), [&](double d) {
                    return value->value >= multi_nozzle_min_layer_height(d, 0.) - EPSILON &&
                           value->value <= multi_nozzle_max_layer_height(d, 0.) + EPSILON;
                });
        }
    }
    if (option.type() == coInt)
        return in_range(option.getInt());
    if (const auto *values = dynamic_cast<const ConfigOptionVector<double> *>(&option))
        for (size_t i = 0; i < values->size(); ++i)
            if (!values->is_nil(i) && !in_range(values->values[i]))
                return false;
    if (const auto *values = dynamic_cast<const ConfigOptionVector<FloatOrPercent> *>(&option))
        for (size_t i = 0; i < values->size(); ++i)
            if (!values->is_nil(i) && !in_range(values->values[i].value))
                return false;
    return true;
}

// Preserve sparse object/part/range overrides by matching drive/flow labels. A foreign row number
// has no meaning in the target process. Unknown or conflicting rows are reported once to the caller.
struct ForeignProcessImport {
    const DynamicPrintConfig &printer, &process, &source;
    const std::set<std::string> &substituted;
    std::set<std::string> &skipped;

    void copy(const std::string &key, const DynamicPrintConfig &from, DynamicPrintConfig &to, bool local) const
    {
        const auto *value = from.option(key);
        const auto *definition = print_config_def.get(key);
        const auto *base = process.option(key);
        if (!portable_process_key(key) || substituted.count(key) || !value || !definition || !base ||
            value->type() != base->type() || !portable_process_range(*value, *definition, printer)) {
            skipped.insert(key);
            return;
        }
        const auto *vector = dynamic_cast<const ConfigOptionVectorBase *>(value);
        if (vector == nullptr || vector->size() == 1) {
            if (!value->is_nil())
                to.set_key_value(key, value->clone());
            return;
        }
        const auto *source_rows = from.option<ConfigOptionStrings>("print_extruder_variant");
        if (!source_rows)
            source_rows = source.option<ConfigOptionStrings>("print_extruder_variant");
        const auto *target_rows = process.option<ConfigOptionStrings>("print_nozzle_types");
        const bool supports_sparse = value->type() == coFloats || value->type() == coInts || value->type() == coBools ||
                                     value->type() == coPercents || value->type() == coFloatsOrPercents;
        if (!supports_sparse || !source_rows || source_rows->size() != vector->size() || !target_rows || target_rows->empty() ||
            nozzle_type_parameter_storage(NozzleParameterTable::Process, key) != NozzleTypeParameterStorage::Type) {
            skipped.insert(key);
            return;
        }
        std::unique_ptr<ConfigOption> result = local ? make_nil_local_process_parameter(value->type(), target_rows->size()) :
                                                      std::unique_ptr<ConfigOption>(base->clone());
        auto *projected = static_cast<ConfigOptionVectorBase *>(result.get());
        projected->resize(target_rows->size());
        const auto values = vector->vserialize();
        std::map<size_t, std::string> transferred;
        for (size_t i = 0; i < source_rows->size(); ++i) {
            if (vector->is_nil(i))
                continue;
            const auto found = std::find(target_rows->values.begin(), target_rows->values.end(), source_rows->values[i]);
            if (found == target_rows->values.end()) {
                skipped.insert(key);
                continue;
            }
            const size_t row = size_t(found - target_rows->values.begin());
            auto inserted = transferred.emplace(row, values[i]);
            if (!inserted.second && inserted.first->second != values[i]) {
                skipped.insert(key);
                return;
            }
            projected->set_at(value, row, i);
        }
        if (!transferred.empty()) {
            if (local)
                to.set_key_value("print_nozzle_types", target_rows->clone());
            to.set_key_value(key, result.release());
        }
    }

    void filter_local(ModelConfig &config) const
    {
        DynamicPrintConfig filtered;
        for (const auto &key : config.keys()) {
            if (key == "extruder" || key == "wall_filament" || key == "sparse_infill_filament" ||
                key == "solid_infill_filament" || key == "support_filament" || key == "support_interface_filament")
                filtered.set_key_value(key, config.option(key)->clone());
            else if (!is_process_variant_selector(key) && key != "print_extruder_id")
                copy(key, config.get(), filtered, true);
        }
        config.assign_config(std::move(filtered));
    }
};

void convert_foreign_layout(const DynamicPrintConfig &source, const DynamicPrintConfig &printer,
                            const PlateDataPtrs &plates, Model &model)
{
    const auto *target_area = printer.option<ConfigOptionPoints>("printable_area");
    if (!target_area || target_area->size() < 3)
        return;
    const auto *source_area = source.option<ConfigOptionPoints>("printable_area");
    if (plates.size() > 1 && (!source_area || source_area->size() < 3))
        return;
    const BoundingBoxf target_bounds(target_area->values);
    const BoundingBoxf source_bounds = source_area && source_area->size() >= 3 ? BoundingBoxf(source_area->values) : target_bounds;
    const auto *excluded = printer.option<ConfigOptionPoints>("bed_exclude_area");
    const bool fit_to_rectangle = (!excluded || excluded->size() < 3) &&
                                  BuildVolume(target_area->values, 0.).type() == BuildVolume_Type::Rectangle;
    struct PlateGroup {
        Vec2d source_origin, target_origin;
        BoundingBoxf bounds;
        std::vector<std::pair<ModelObject *, ModelInstance *>> instances;
    };
    std::vector<PlateGroup> groups(std::max<size_t>(1, plates.size()));
    const int columns = compute_colum_count(int(groups.size()));
    for (size_t p = 0; p < groups.size(); ++p) {
        // Both slicers leave a 20% gap between adjacent plates.
        const Vec2d grid(1.2 * (p % columns), -1.2 * (p / columns));
        groups[p].source_origin = grid.cwiseProduct(source_bounds.size());
        groups[p].target_origin = grid.cwiseProduct(target_bounds.size());
    }
    for (auto *object : model.objects) {
        for (size_t i = 0; i < object->instances.size(); ++i) {
            const BoundingBoxf3 box = object->instance_convex_hull_bounding_box(i);
            PlateGroup *group = nullptr;
            for (size_t p = 0; p < groups.size(); ++p) {
                if (p < plates.size() && plates[p]) {
                    const auto entry = plates[p]->obj_inst_map.find(object->from_loaded_id);
                    if (entry != plates[p]->obj_inst_map.end() && entry->second.first == int(i)) {
                        group = &groups[p];
                        break;
                    }
                }
                // Older archives can omit duplicate instances from the plate membership map.
                if (box.defined && source_bounds.contains(box.center().head<2>() - groups[p].source_origin))
                    group = &groups[p];
            }
            if (group) {
                group->instances.emplace_back(object, object->instances[i]);
                if (box.defined) {
                    group->bounds.merge(Vec2d(box.min.head<2>() - group->source_origin));
                    group->bounds.merge(Vec2d(box.max.head<2>() - group->source_origin));
                }
            }
        }
    }
    for (const auto &group : groups) {
        Vec2d shift = group.target_origin - group.source_origin;
        if (fit_to_rectangle && group.bounds.defined && !target_bounds.contains(group.bounds) &&
            (group.bounds.size().array() <= target_bounds.size().array()).all()) {
            for (int axis = 0; axis < 2; ++axis) {
                const double min_shift = target_bounds.min[axis] - group.bounds.min[axis];
                const double max_shift = target_bounds.max[axis] - group.bounds.max[axis];
                shift[axis] += std::clamp(0., min_shift, max_shift);
            }
        }
        if (!shift.isZero(0.))
            for (const auto &[object, instance] : group.instances) {
                instance->set_offset(instance->get_offset() + to_3d(shift, 0.));
                object->invalidate_bounding_box();
            }
    }
}

// A material may be used on several plates. Compare only assignments of plates using it;
// a mixed-hotend machine can have several nozzle sizes on a single logical extruder.
void resolve_foreign_diameters(DynamicPrintConfig &intent, const DynamicPrintConfig &source, const PlateDataPtrs &plates,
                               const Model &model)
{
    if (!intent.has("filament_colour"))
        intent.set_key_value("filament_colour", new ConfigOptionStrings());
    auto &colours = intent.option<ConfigOptionStrings>("filament_colour")->values;
    const auto *names = intent.option<ConfigOptionStrings>("filament_settings_id");
    size_t count = std::max(colours.size(), names ? names->size() : size_t(0));
    const auto *mixed = intent.option<ConfigOptionString>("mixed_filament_definitions");
    std::vector<std::set<int>> used(plates.size());
    for (const auto *object : model.objects) {
        std::set<int> materials;
        if (object->config.has("extruder"))
            materials.insert(object->config.extruder());
        for (const auto *volume : object->volumes) {
            const auto ids = volume->get_extruders();
            materials.insert(ids.begin(), ids.end());
        }
        if ((!mixed || mixed->value.empty()) && !materials.empty() && *materials.rbegin() > 0) {
            if (size_t(*materials.rbegin()) >= CONST_FILAMENTS.size() && size_t(*materials.rbegin()) > count)
                throw ConfigurationError("Unsupported filament number: " + std::to_string(*materials.rbegin()));
            count = std::max(count, size_t(*materials.rbegin()));
        }
        for (size_t p = 0; p < plates.size(); ++p)
            if (plates[p] && plates[p]->obj_inst_map.count(object->from_loaded_id))
                used[p].insert(materials.begin(), materials.end());
    }
    colours.resize(count, "#FFFFFF");
    if (!intent.has("filament_diameter_map"))
        intent.set_key_value("filament_diameter_map", new ConfigOptionStrings());
    auto &targets = intent.option<ConfigOptionStrings>("filament_diameter_map")->values;
    targets.resize(count);
    const auto *source_diameters = source.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *map = source.option<ConfigOptionInts>("filament_map");
    auto uniform_diameter = [](const std::vector<double> &values) {
        return !values.empty() && std::all_of(values.begin(), values.end(), [&](double d) {
            return d > 0. && std::abs(d - values.front()) < EPSILON;
        }) ? values.front() : 0.;
    };
    for (size_t slot = 0; slot < count; ++slot) {
        if (!targets[slot].empty()) {
            std::istringstream value(targets[slot]);
            value.imbue(std::locale::classic());
            double diameter = 0.;
            if (!(value >> diameter) || !value.eof() || !std::isfinite(diameter) || diameter <= 0.)
                targets[slot] = "unresolved";
            continue;
        }
        const bool used_on_known_plate = std::any_of(used.begin(), used.end(), [&](const auto &ids) { return ids.count(int(slot + 1)); });
        const int global = map && slot < map->size() ? map->values[slot] : 0;
        std::set<double> candidates;
        for (size_t p = 0; p < plates.size(); ++p) {
            const auto *plate = plates[p];
            if (!plate || (used_on_known_plate && !used[p].count(int(slot + 1))))
                continue;
            const int logical = slot < plate->source_filament_maps.size() && plate->source_filament_maps[slot] > 0 ?
                plate->source_filament_maps[slot] : global;
            if (const auto &inventory = plate->source_nozzles) {
                const auto &by_slot = inventory->filament_diameters;
                const auto &by_logical = inventory->logical_diameters;
                if (slot < by_slot.size() && by_slot[slot] > 0.)
                    candidates.insert(by_slot[slot]);
                else if (logical > 0 && size_t(logical) <= by_logical.size())
                    candidates.insert(by_logical[logical - 1]);
                else
                    candidates.insert(uniform_diameter(by_logical));
            } else if (source_diameters && !source_diameters->empty()) {
                // Without a source inventory there is no verified logical-to-physical ordering.
                candidates.insert(uniform_diameter(source_diameters->values));
            }
        }
        if (plates.empty() && source_diameters && !source_diameters->empty())
            candidates.insert(uniform_diameter(source_diameters->values));
        targets[slot] = candidates.size() == 1 && *candidates.begin() > 0. ?
            ConfigOptionFloat(*candidates.begin()).serialize() : "unresolved";
    }
}

wxString foreign_project_import_notice(const DynamicPrintConfig &intent, const std::vector<size_t> &unresolved_slots,
                                       const std::set<std::string> &skipped)
{
    wxString notice;
    if (!unresolved_slots.empty()) {
        const auto *names = intent.option<ConfigOptionStrings>("filament_settings_id");
        const auto *diameters = intent.option<ConfigOptionStrings>("filament_diameter_map");
        wxArrayString slots;
        for (size_t slot : unresolved_slots) {
            wxString label = wxString::Format("%u", static_cast<unsigned>(slot + 1));
            if (names && slot < names->size() && !names->values[slot].empty())
                label += " " + from_u8(names->values[slot]);
            if (diameters && slot < diameters->size()) {
                const std::string &diameter = diameters->values[slot];
                if (!diameter.empty() && diameter != "unresolved")
                    label += " (" + from_u8(diameter) + " mm)";
            }
            slots.Add(label);
        }
        notice = wxString::Format(_L("Check the material and nozzle for these filament slots before slicing: %s"), wxJoin(slots, ',', '\0'));
    }
    if (!skipped.empty()) {
        if (!notice.empty())
            notice += "\n";
        notice += wxString::Format(_L("The following process settings use local defaults: %s"), from_u8(boost::algorithm::join(skipped, ", ")));
    }
    return notice;
}
} // namespace

std::unique_ptr<PresetBundle> Check3mfVendor::prepare_foreign_nozzle_project(
    const DynamicPrintConfig &source, const PlateDataPtrs &plates, Model &model, const ConfigSubstitutionContext &substitutions,
    wxString &notice)
{
    const PresetBundle &bundle = *wxGetApp().preset_bundle;
    const Preset *printer = bundle.printers.find_preset(m_printerPresetName, false);
    if (!printer || !has_nozzle_type_parameters(printer->config))
        return nullptr;
    const bool current = bundle.printers.get_selected_preset_name() == printer->name;
    const DynamicPrintConfig &hardware = current ? bundle.printers.get_edited_preset().config : printer->config;
    const auto *default_process = hardware.option<ConfigOptionString>("default_print_profile");
    const Preset *process = current ? &bundle.prints.get_edited_preset() :
        (default_process ? bundle.prints.find_preset(default_process->value, false) : nullptr);
    if (!process || !has_nozzle_type_parameters(process->config))
        throw ConfigurationError("Missing local process preset for " + printer->name);

    DynamicPrintConfig intent, target;
    for (const char *key : {"filament_settings_id", "filament_ids", "filament_type", "filament_colour", "filament_diameter",
             "filament_diameter_map", "mixed_filament_definitions", "mixed_filament_gradient_mode",
             "mixed_filament_height_lower_bound", "mixed_filament_height_upper_bound"})
        if (const auto *option = source.option(key))
            intent.set_key_value(key, option->clone());
    resolve_foreign_diameters(intent, source, plates, model);
    target.set_key_value("printer_settings_id", new ConfigOptionString(printer->name));
    target.set_key_value("print_settings_id", new ConfigOptionString(process->name));
    std::set<std::string> skipped, substituted(substitutions.unrecogized_keys.begin(), substitutions.unrecogized_keys.end());
    for (const auto &substitution : substitutions.substitutions)
        if (substitution.opt_def)
            substituted.insert(substitution.opt_def->opt_key);
    for (const auto *plate : plates) {
        if (!plate || !plate->source_nozzles || plate->source_nozzles->untranslated_mixed_slots.empty())
            continue;
        auto &targets = intent.option<ConfigOptionStrings>("filament_diameter_map")->values;
        for (size_t slot : plate->source_nozzles->untranslated_mixed_slots)
            if (slot < targets.size())
                targets[slot] = "unresolved";
        skipped.insert("filament_mixed_components");
        break;
    }
    ForeignProcessImport transfer{hardware, process->config, source, substituted, skipped};
    if (const auto *diff = source.option<ConfigOptionStrings>("different_settings_to_system"); diff && !diff->empty()) {
        // The first row belongs to the process. Other rows describe material and printer overrides.
        std::vector<std::string> keys;
        boost::split(keys, diff->values.front(), boost::is_any_of(";"), boost::token_compress_on);
        if (std::find(keys.begin(), keys.end(), "enable_support") != keys.end() && source.has("support_type"))
            keys.emplace_back("support_type");
        for (const std::string &key : keys)
            if (!key.empty())
                transfer.copy(key, source, target, false);
    }
    std::vector<size_t> unresolved_slots;
    auto prepared = bundle.prepare_foreign_nozzle_project(intent, target, unresolved_slots);
    prepared->project_config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(
        import_bed_type(*prepared, prepared->printers.get_edited_preset())));
    for (const auto &material : model.materials)
        transfer.filter_local(material.second->config);
    for (auto *object : model.objects) {
        transfer.filter_local(object->config);
        for (auto *volume : object->volumes)
            transfer.filter_local(volume->config);
        for (auto &range : object->layer_config_ranges)
            transfer.filter_local(range.second);
    }
    for (auto *plate : plates) {
        if (!plate)
            continue;
        DynamicPrintConfig filtered;
        for (const auto &key : plate->config.keys())
            transfer.copy(key, plate->config, filtered, false);
        plate->config = std::move(filtered);
    }
    convert_foreign_layout(source, hardware, plates, model);
    notice = foreign_project_import_notice(intent, unresolved_slots, skipped);
    m_bNeedSelectPrinterPreset = false;
    m_vtPlateObject.clear();
    return prepared;
}

bool Check3mfVendor::doSelectPrinterPreset()
{
    bool printer_preset_changed = false;
    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
                               << ": called, pending=" << m_bNeedSelectPrinterPreset
                               << ", confirmed=" << m_printerPresetName;
    if (m_bNeedSelectPrinterPreset) {
        PresetBundle& preset_bundle = *wxGetApp().preset_bundle;
        const std::string previous_preset = preset_bundle.printers.get_selected_preset_name();
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
                                   << ": applying confirmed printer preset=" << m_printerPresetName
                                   << ", previous=" << previous_preset;
        if (!m_printerPresetName.empty() &&
            previous_preset != m_printerPresetName) {
            Preset* confirmed_preset = preset_bundle.printers.find_preset(m_printerPresetName, false, true);
            if (confirmed_preset != nullptr && confirmed_preset->is_visible &&
                preset_bundle.printers.select_preset_by_name(m_printerPresetName, true)) {
                preset_bundle.update_compatible(PresetSelectCompatibleType::Always);
                printer_preset_changed = preset_bundle.printers.get_selected_preset_name() == m_printerPresetName;
            } else {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__
                                         << ": failed to select confirmed printer preset=" << m_printerPresetName;
            }
        }
        Preset* processPreset = wxGetApp().preset_bundle->prints.find_preset(m_defaultProcess);
        if (processPreset != nullptr) {
            std::vector<std::string> dirty_options = processPreset->config.diff(m_process_config);
            if (dirty_options.size() > 0) {
                for (auto iter = m_process_config.cbegin(); iter != m_process_config.cend(); ++iter) {
                    processPreset->config.optptr(iter->first, true)->set(iter->second.get());
                }
            }
        }
        recalc_flushing_volumes(*wxGetApp().preset_bundle);
        // Project-only settings (for example mixed filament definitions) do not
        // modify the process preset. Use the same comparison as the preset editor.
        preset_bundle.prints.update_dirty();
        // Flushing settings are reconciled by the import caller after the final filament topology is loaded.
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__
                                   << ": completed, selected=" << preset_bundle.printers.get_selected_preset_name()
                                   << ", changed=" << printer_preset_changed;
    }
    m_bNeedSelectPrinterPreset = false;
    return printer_preset_changed;
}

bool Check3mfVendor::isCreality3mf() {
    return m_isCreality3mf;
}

void Check3mfVendor::updatePlateObject(const PlateDataPtrs& plate_data, const Slic3r::Model& model,
                                       const DynamicPrintConfig& source_config)
{
    m_vtPlateObject.assign(plate_data.size(), {});
    if (plate_data.empty() || model.objects.empty())
        return;

    std::vector<int> object_plate(model.objects.size(), -1);
    size_t reconstructed_count = 0;

    const ConfigOptionPoints* printable_area = source_config.opt<ConfigOptionPoints>("printable_area");
    if (printable_area != nullptr && !printable_area->values.empty()) {
        const BoundingBoxf source_bed_bbox(printable_area->values);
        const Vec2d        source_bed_size = source_bed_bbox.size();
        const int          plate_cols = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(plate_data.size()))));
        constexpr double   plate_gap_ratio = 1.0 / 5.0;

        if (source_bed_bbox.defined && source_bed_size.x() > 0.0 && source_bed_size.y() > 0.0 && plate_cols > 0) {
            for (size_t object_idx = 0; object_idx < model.objects.size(); ++object_idx) {
                const ModelObject* object = model.objects[object_idx];
                if (object == nullptr)
                    continue;

                for (size_t instance_idx = 0; instance_idx < object->instances.size() && object_plate[object_idx] < 0;
                     ++instance_idx) {
                    const BoundingBoxf3 instance_bbox = object->instance_convex_hull_bounding_box(instance_idx);
                    if (!instance_bbox.defined)
                        continue;

                    for (size_t plate_idx = 0; plate_idx < plate_data.size(); ++plate_idx) {
                        const int row = static_cast<int>(plate_idx) / plate_cols;
                        const int col = static_cast<int>(plate_idx) % plate_cols;
                        const double origin_x = col * source_bed_size.x() * (1.0 + plate_gap_ratio);
                        const double origin_y = -row * source_bed_size.y() * (1.0 + plate_gap_ratio);
                        const double plate_min_x = source_bed_bbox.min.x() + origin_x;
                        const double plate_max_x = source_bed_bbox.max.x() + origin_x;
                        const double plate_min_y = source_bed_bbox.min.y() + origin_y;
                        const double plate_max_y = source_bed_bbox.max.y() + origin_y;

                        const bool intersects_source_plate =
                            instance_bbox.max.x() >= plate_min_x && instance_bbox.min.x() <= plate_max_x &&
                            instance_bbox.max.y() >= plate_min_y && instance_bbox.min.y() <= plate_max_y;
                        if (intersects_source_plate) {
                            object_plate[object_idx] = static_cast<int>(plate_idx);
                            m_vtPlateObject[plate_idx].emplace_back(static_cast<int>(object_idx));
                            ++reconstructed_count;
                            break;
                        }
                    }
                }
            }
        }
    }

    // Keep the explicit map as a fallback for malformed geometry or a missing
    // source printable_area, but never let it exclude otherwise valid objects.
    size_t metadata_fallback_count = 0;
    for (size_t plate_idx = 0; plate_idx < plate_data.size(); ++plate_idx) {
        for (const auto& item : plate_data[plate_idx]->obj_inst_map) {
            for (size_t object_idx = 0; object_idx < model.objects.size(); ++object_idx) {
                if (object_plate[object_idx] < 0 && model.objects[object_idx] != nullptr &&
                    item.first == model.objects[object_idx]->from_loaded_id) {
                    object_plate[object_idx] = static_cast<int>(plate_idx);
                    m_vtPlateObject[plate_idx].emplace_back(static_cast<int>(object_idx));
                    ++metadata_fallback_count;
                    break;
                }
            }
        }
    }

    const size_t unassigned_count =
        static_cast<size_t>(std::count(object_plate.begin(), object_plate.end(), -1));
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__
                            << boost::format(": plates=%1%, objects=%2%, reconstructed=%3%, metadata_fallback=%4%, unassigned=%5%")
                                   % plate_data.size() % model.objects.size() % reconstructed_count % metadata_fallback_count
                                   % unassigned_count;
}
void Check3mfVendor::centerModelToPlate(View3D* view3D, Sidebar* sidebar)
{
    if (!m_isCreality3mf)
    {
        for (int i = 0; i < m_vtPlateObject.size(); ++i) {
            view3D->select_object_from_idx(m_vtPlateObject[i]);
            sidebar->obj_list()->update_selections();
            view3D->center_selected_plate(i);
        }
        m_vtPlateObject.clear();
    }
}

bool ChoosePresetDlg::confirm_project_printer(wxWindow* parent, const DynamicPrintConfig& config, const std::string& previous_model,
                                               BusyCursor& busy, std::string& alternate)
{
    alternate.clear();
    const auto* saved = config.option<ConfigOptionString>("printer_settings_id");
    if (!saved || saved->value.empty())
        return true;

    const auto& bundle = *wxGetApp().preset_bundle;
    const auto& current = bundle.printers.get_edited_preset();
    const auto* incoming = config.option<ConfigOptionString>("printer_model");
    const auto* active = current.config.option<ConfigOptionString>("printer_model");
    const std::string& before = previous_model.empty() && active ? active->value : previous_model;
    if (incoming && !incoming->value.empty() && !before.empty()) {
        if (incoming->value == before)
            return true;
    } else {
        const auto* local = bundle.printers.find_preset(saved->value, false);
        if (!local || bundle.printer_model_identity(*local) == bundle.printer_model_identity(current))
            return true;
    }

    busy.reset();
    ChoosePresetDlg dialog(parent, saved->value, false, true);
    int result;
    if (Test::enable_test && !test_project_printer.empty()) {
        const auto& names = dialog.m_comboPresetNames;
        result = std::find(names.begin(), names.end(), test_project_printer) != names.end() ? wxID_OK : wxID_CANCEL;
        dialog.m_printerPresetName = test_project_printer;
    } else {
        result = dialog.ShowModal();
    }
    busy.set();
    if (result == 0) // DPIDialog suppresses modal windows during unattended tests.
        return true;
    if (result != wxID_OK)
        return false;
    // The importer resolves embedded names and nozzle variants. Only override an explicit change.
    if (dialog.m_printerPresetName != saved->value)
        alternate = dialog.m_printerPresetName;
    return true;
}

ChoosePresetDlg::ChoosePresetDlg(wxWindow* parent, const std::string& printerSettingId, bool isCurPrinterProject, bool mismatch)
    : StyledDialog(parent, wxID_ANY, mismatch ? _L("Printer model mismatch") : _L("Tips"),
                   wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
{
    const int margin = FromDIP(24);
    auto* main_sizer = new wxBoxSizer(wxVERTICAL);
    m_message = mismatch ?
        _L("The printer model in the 3MF differs from the current one. Select a printer preset for slicing.\nThe preset saved in the 3MF is selected by default.") :
        _L("This project file is not from Creality Print. Please select the printer preset you want to use for slicing.");
    m_tip = new wxStaticText(this, wxID_ANY, m_message);
    m_tip->SetForegroundColour(DialogStyle::Text());
    main_sizer->Add(m_tip, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, margin);
    main_sizer->AddSpacer(FromDIP(16));
    m_combo = new ::ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, 0, nullptr, wxCB_READONLY);
    m_combo->EnableAutoPopupDirection(false);
    m_combo->Bind(wxEVT_COMBOBOX, &ChoosePresetDlg::OnComboboxSelected, this);

    const std::vector<std::string> sidebarItems = wxGetApp().plater()->sidebar_printer().texts_of_combo_printer();
    const int sidebarSelection = wxGetApp().plater()->sidebar_printer().get_selection_combo_printer();
    bool isProjectPreset = false;
    int  firstCrealityPresetIdx = -1;
    int  defaultPrinterSettingId = -1;
    int  currentPrinterPresetIdx = -1;
    for (int i = 0; i < sidebarItems.size(); ++i) {
        const std::string& item = sidebarItems[i];
        if (wxString::FromUTF8(item) == wxString("------ " + _L("User presets") + " ------") ||
            wxString::FromUTF8(item) == wxString("------ " + _L("System presets") + " ------")) {
            isProjectPreset = false;
        }
        if (wxString::FromUTF8(item) == wxString("------ " + _L("Project-inside presets") + " ------")) {
            isProjectPreset = true;
        }
        if (isProjectPreset) {
            continue;
        }
        if (wxString::FromUTF8(item) == wxString("------ " + _L("Select/Remove printers(system presets)") + " ------") ||
            wxString::FromUTF8(item) == wxString("------ " + _L("Create Nozzle") + " ------") ||
            wxString::FromUTF8(item) == wxString("------ " + _L("Create printer") + " ------")) {
            continue;
        }

        const std::string displayName = Preset::remove_suffix_modified(item);
        const std::string presetName = wxGetApp().preset_bundle->get_preset_name_by_alias(Preset::TYPE_PRINTER, displayName);
        auto preset = wxGetApp().preset_bundle->printers.find_preset(presetName, false, true);
        const int comboIdx = m_combo->GetCount();

        // Get index of the first Creality system preset
        if (firstCrealityPresetIdx == -1 && /*item.find("Creality") != std::string::npos*/
            preset != nullptr && preset->is_system && 
            (preset->name.find("Creality") != std::string::npos||preset->name.find("SPARKX") != std::string::npos)) {
            firstCrealityPresetIdx = comboIdx;
        }

        // Get index of the printer preset referenced by 3mf file
        if (!printerSettingId.empty() && defaultPrinterSettingId == -1 && presetName == printerSettingId &&
            preset != nullptr && !preset->is_project_embedded){
            defaultPrinterSettingId = comboIdx;
        }

        m_combo->AppendString(wxString::FromUTF8(item.c_str()));
#ifndef __WXGTK__
        // GTK tooltips can deactivate the modal dialog and dismiss its dropdown.
        // DropDown still shows the full text for ellipsized rows.
        m_combo->SetItemTooltip(m_combo->GetCount() - 1, wxString::FromUTF8(item.c_str()));
#endif
        m_comboPresetNames.emplace_back(preset != nullptr ? preset->name : std::string());
        if (i == sidebarSelection && preset != nullptr)
            currentPrinterPresetIdx = comboIdx;
    }

    // A project-only printer may not exist in the sidebar until after import.
    if (mismatch && defaultPrinterSettingId < 0) {
        defaultPrinterSettingId = m_combo->GetCount();
        m_combo->AppendString(wxString::FromUTF8(printerSettingId));
        m_comboPresetNames.push_back(printerSettingId);
    }
    m_comboLastSelected = mismatch ? defaultPrinterSettingId :
                          (isCurPrinterProject ? firstCrealityPresetIdx : currentPrinterPresetIdx);
    if (m_comboLastSelected < 0)
        m_comboLastSelected = defaultPrinterSettingId >= 0 ? defaultPrinterSettingId : firstCrealityPresetIdx;
    if (m_comboLastSelected < 0) {
        for (int i = 0; i < m_comboPresetNames.size(); ++i) {
            if (!m_comboPresetNames[i].empty()) {
                m_comboLastSelected = i;
                break;
            }
        }
    }

    if (m_comboLastSelected >= 0) {
        m_combo->SetSelection(m_comboLastSelected);
        m_printerPresetName = m_comboPresetNames[m_comboLastSelected];
        m_printerPresetIdx  = m_comboLastSelected;
    }
#ifndef __WXGTK__
    m_combo->SetToolTip(wxString::FromUTF8(m_printerPresetName));
#endif
    main_sizer->Add(m_combo, 0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, margin);
    auto* confirm = AddConfirmFooter(*main_sizer, mismatch ? _L("Confirm") : _L("OK"), true);
    confirm->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (!m_printerPresetName.empty())
            EndModal(wxID_OK);
    });
    SetDialogContentSizer(main_sizer, true, HeaderSize::Compact);
    on_dpi_changed(wxRect());
    CenterOnParent();
}

void ChoosePresetDlg::on_dpi_changed(const wxRect&)
{
    const int width = FromDIP(500);
    m_tip->SetLabel(m_message);
    m_tip->Wrap(width);
    m_combo->SetMinSize(wxSize(width, FromDIP(32)));
    RefreshDialogChrome();
#ifdef __WXGTK__
    // Fit the client area before GTK has measured the title bar.
    GetSizer()->Fit(this);
#else
    Fit();
#endif
    Layout();
}

void ChoosePresetDlg::OnComboboxSelected(wxCommandEvent& evt)
{
    auto selected_item = evt.GetSelection();
    if (selected_item < 0 || selected_item >= m_comboPresetNames.size()) {
        return;
    }
    if (m_comboPresetNames[selected_item].empty()) {
        m_combo->SetSelection(m_comboLastSelected);
    } else {
        m_comboLastSelected = selected_item;
        m_printerPresetName = m_comboPresetNames[selected_item];
        m_printerPresetIdx  = selected_item;
#ifndef __WXGTK__
        m_combo->SetToolTip(wxString::FromUTF8(m_printerPresetName));
#endif
    }
    evt.Skip();
}

} // namespace GUI
}
