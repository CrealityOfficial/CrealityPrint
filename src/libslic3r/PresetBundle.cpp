#include <cassert>

#include "LegacyK3Project.hpp"
#include "NozzlePreset.hpp"
#include "PresetBundle.hpp"
#include "PresetConfigCache.hpp"
#include "FlushVolCalc.hpp"
#include "FDM/MachineVender.hpp"
#include "MaterialListManager.hpp"
#include "MixedFilament.hpp"  // 添加这行
#include "TextureMapping.hpp"
#include "VirtualFilamentResolver.hpp"
#include "PrintConfig.hpp"
#include "PrintHostConfig.hpp"
#include "I18N.hpp"
#include "libslic3r.h"
#include "Utils.hpp"
#include "Model.hpp"
#include "format.hpp"
#include "libslic3r_version.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <iomanip>
#include <locale>
#include <optional>
#include <set>
#include <sstream>
#include <fstream>
#include <unordered_set>
#include <nlohmann/json.hpp>
#include <boost/filesystem.hpp>
#include <boost/algorithm/clamp.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/range/adaptor/transformed.hpp>
#include <boost/nowide/cenv.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/locale.hpp>
#include <boost/log/trivial.hpp>
#include <miniz/miniz.h>
#include "buildinfo.h"

// Store the print/filament/printer presets into a "presets" subdirectory of the Slic3rPE config dir.
// This breaks compatibility with the upstream Slic3r if the --datadir is used to switch between the two versions.
//#define SLIC3R_PROFILE_USE_PRESETS_SUBDIR

namespace Slic3r {

bool preserve_project_owned_options(DynamicConfig &destination, const ConfigBase &project)
{
    bool changed = false;
    const auto copy_option = [&](const char *key, const ConfigOption *source) {
        if (source == nullptr || source->is_nil())
            return;
        const ConfigOption *current = destination.option(key);
        if (current == nullptr || *current != *source) {
            destination.set_key_value(key, source->clone());
            changed = true;
        }
    };
    if (const auto *bed = project.option<ConfigOptionEnum<BedType>>("curr_bed_type");
        bed != nullptr && bed->value != btDefault && bed->value != btCount)
        copy_option("curr_bed_type", bed);
    if (const auto *matrix = project.option<ConfigOptionFloats>("transmittance_matrix");
        matrix != nullptr && !matrix->values.empty())
        copy_option("transmittance_matrix", matrix);
    return changed;
}

static std::vector<std::string> s_project_options {
    "flush_volumes_vector", 
    "transmittance_matrix", 
    "flush_volumes_matrix",
    "flush_volumes_changed",
    // BBS
    "filament_colour",
    // Create and carry complete per-slot colour state with the project.
    "filament_multi_colour",
    "filament_colour_type",
    "filament_map_mode",
    "filament_map",
    "multi_nozzle_diameter_mode",
    "filament_diameter_map",
    "filament_replacement_pending",
    "filament_volume_map",
    "filament_map_2",
    "wipe_tower_x",
    "wipe_tower_y",
    //"wipe_tower_rotation_angle",
    "curr_bed_type",
    "variant_index",
    "variant_id",
    "flush_multiplier",
    "creality_flush_time",
    // NOTE: multicolor_method is intentionally NOT a project option. It is a printer
    // capability supplied by the machine preset, and project_config has no machine-level
    // source for it (it would only ever get FullPrintConfig::defaults(), i.e. false),
    // which silently overrides the machine value because project_config is applied last
    // in full_config().
    "belt_Z_offset",
    // Mixed filament settings
    "mixed_filament_gradient_mode",
    "mixed_filament_height_lower_bound",
    "mixed_filament_height_upper_bound",
    "mixed_filament_advanced_dithering",
    "mixed_filament_surface_indentation",
    "mixed_filament_definitions",
    // ImageMap Texture Mapping is project-scoped. The definitions key affects
    // slicing; global settings contains preview-only state.
    "texture_mapping_definitions",
    "texture_mapping_global_settings",
    "mixed_color_layer_height_a",
    "mixed_color_layer_height_b",
    "dithering_z_step_size",
    "dithering_local_z_mode",
    "dithering_step_painted_zones_only",
};

static void load_texture_mapping_global_settings(PresetBundle &bundle)
{
    const ConfigOptionString *option =
        bundle.project_config.option<ConfigOptionString>(
            "texture_mapping_global_settings");
    const TextureMappingGlobalSettingsLoadResult result =
        bundle.texture_mapping_global_settings.load(
            option != nullptr ? option->value : std::string());
    for (const std::string &diagnostic : result.diagnostics)
        BOOST_LOG_TRIVIAL(warning) << diagnostic;

    // Global settings are display-only. Unlike definitions, malformed or
    // future data is deliberately replaced by the safe canonical defaults.
    if (result.recovered_to_defaults()) {
        bundle.project_config
            .option<ConfigOptionString>(
                "texture_mapping_global_settings", true)->value =
                    bundle.texture_mapping_global_settings.serialize();
    }
}

//BBS: add BBL as default
const char *PresetBundle::BBL_BUNDLE = "Custom";
const char *PresetBundle::BBL_DEFAULT_PRINTER_MODEL = "MyKlipper 0.4 nozzle";
const char *PresetBundle::BBL_DEFAULT_PRINTER_VARIANT = "0.4";
const char *PresetBundle::BBL_DEFAULT_FILAMENT = "My Generic PLA";

PresetBundle::PresetBundle()
    : prints(Preset::TYPE_PRINT, Preset::print_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()))
    , filaments(Preset::TYPE_FILAMENT, Preset::filament_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()), "Default Filament")
    , sla_materials(Preset::TYPE_SLA_MATERIAL, Preset::sla_material_options(), static_cast<const SLAMaterialConfig &>(SLAFullPrintConfig::defaults()))
    , sla_prints(Preset::TYPE_SLA_PRINT, Preset::sla_print_options(), static_cast<const SLAPrintObjectConfig &>(SLAFullPrintConfig::defaults()))
    , printers(Preset::TYPE_PRINTER, Preset::printer_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()), "Default Printer")
    , physical_printers(PhysicalPrinter::printer_options())
{
    prints.m_owner = this;
    sla_prints.m_owner = this;
    filaments.m_owner = this;
    sla_materials.m_owner = this;
    printers.m_owner = this;

    // The following keys are handled by the UI, they do not have a counterpart in any StaticPrintConfig derived classes,
    // therefore they need to be handled differently. As they have no counterpart in StaticPrintConfig, they are not being
    // initialized based on PrintConfigDef(), but to empty values (zeros, empty vectors, empty strings).
    //
    // "compatible_printers", "compatible_printers_condition", "inherits",
    // "print_settings_id", "filament_settings_id", "printer_settings_id", "printer_settings_id"
    // "printer_model", "printer_variant", "default_print_profile", "default_filament_profile"

    // Create the ID config keys, as they are not part of the Static print config classes.
    this->prints.default_preset().config.optptr("print_settings_id", true);
    this->prints.default_preset().compatible_printers_condition();
    this->prints.default_preset().inherits();

    this->filaments.default_preset().config.option<ConfigOptionStrings>("filament_settings_id", true)->values = {""};
    this->filaments.default_preset().compatible_printers_condition();
    this->filaments.default_preset().inherits();
    // Set all the nullable values to nils.
    this->filaments.default_preset().config.null_nullables();

    this->sla_materials.default_preset().config.optptr("sla_material_settings_id", true);
    this->sla_materials.default_preset().compatible_printers_condition();
    this->sla_materials.default_preset().inherits();

    this->sla_prints.default_preset().config.optptr("sla_print_settings_id", true);
    this->sla_prints.default_preset().config.opt_string("filename_format", true) = "[input_filename_base].sl1";
    this->sla_prints.default_preset().compatible_printers_condition();
    this->sla_prints.default_preset().inherits();

    //this->printers.add_default_preset(Preset::sla_printer_options(), static_cast<const SLAMaterialConfig &>(SLAFullPrintConfig::defaults()), "- default SLA -");
    //this->printers.preset(1).printer_technology_ref() = ptSLA;
    for (size_t i = 0; i < 1; ++i) {
        // The following ugly switch is to avoid printers.preset(0) to return the edited instance, as the 0th default is the current one.
        Preset &preset = this->printers.default_preset(i);
        for (const char* key : {"printer_settings_id", "printer_model", "printer_variant", "thumbnails", "printer_select_mac"})
            preset.config.optptr(key, true);
        //if (i == 0) {
            preset.config.optptr("default_print_profile", true);
            preset.config.option<ConfigOptionStrings>("default_filament_profile", true);
        //} else {
        //    preset.config.optptr("default_sla_print_profile", true);
        //    preset.config.optptr("default_sla_material_profile", true);
        //}
        // default_sla_material_profile
        preset.inherits();
    }

    // Re-activate the default presets, so their "edited" preset copies will be updated with the additional configuration values above.
    this->prints.select_preset(0);
    this->sla_prints.select_preset(0);
    this->filaments.select_preset(0);
    this->sla_materials.select_preset(0);
    this->printers.select_preset(0);

    this->project_config.apply_only(FullPrintConfig::defaults(), s_project_options);
    load_texture_mapping_global_settings(*this);
    this->project_config.option<ConfigOptionInts>("variant_index", true)->values = {0};
    this->project_config.option<ConfigOptionStrings>("variant_id", true)->values = {""};
}

PresetBundle::PresetBundle(const PresetBundle &rhs)
{
    *this = rhs;
}

PresetBundle& PresetBundle::operator=(const PresetBundle &rhs)
{
    if (this == &rhs)
        return *this;
    const std::string calibrate_printer_name = rhs.calibrate_printer == nullptr ? std::string() : rhs.calibrate_printer->name;
    std::vector<std::string> calibrate_filament_names;
    for (const Preset *preset : rhs.calibrate_filaments)
        if (preset != nullptr) calibrate_filament_names.push_back(preset->name);
    m_last_filament_id_remap.clear();
    m_last_filament_palette_append = {};
    prints              = rhs.prints;
    sla_prints          = rhs.sla_prints;
    filaments           = rhs.filaments;
    sla_materials       = rhs.sla_materials;
    printers            = rhs.printers;
    physical_printers   = rhs.physical_printers;

    prints.m_owner = this;
    sla_prints.m_owner = this;
    filaments.m_owner = this;
    sla_materials.m_owner = this;
    printers.m_owner = this;

    filament_presets    = rhs.filament_presets;
    update_filament_presets = rhs.update_filament_presets;
    lastFilamentPresets = rhs.lastFilamentPresets;
    filament_ams_list   = rhs.filament_ams_list;
    ams_multi_color_filment = rhs.ams_multi_color_filment;
    calibrate_printer = calibrate_printer_name.empty() ? nullptr : printers.find_preset(calibrate_printer_name, false);
    calibrate_filaments.clear();
    for (const std::string &name : calibrate_filament_names)
        if (const Preset *preset = filaments.find_preset(name, false)) calibrate_filaments.insert(preset);
    project_config      = rhs.project_config;
    m_nozzle_project_sources = rhs.m_nozzle_project_sources;
    m_project_nozzle_printer = rhs.m_project_nozzle_printer;
    m_nozzle_printer_switch_states = rhs.m_nozzle_printer_switch_states;
    m_nozzle_printer_edits = rhs.m_nozzle_printer_edits;
    m_extruder_mode_drafts = rhs.m_extruder_mode_drafts;
    m_nozzle_process_edits = rhs.m_nozzle_process_edits;
    m_nozzle_filament_edits = rhs.m_nozzle_filament_edits;
    m_single_nozzle_printer = rhs.m_single_nozzle_printer;
    m_single_nozzle_process = rhs.m_single_nozzle_process;
    m_single_nozzle_targets = rhs.m_single_nozzle_targets;
    m_single_nozzle_filaments = rhs.m_single_nozzle_filaments;
    m_single_nozzle_mapping = rhs.m_single_nozzle_mapping;
    m_single_nozzle_flows = rhs.m_single_nozzle_flows;
    m_multi_nozzle_printer = rhs.m_multi_nozzle_printer;
    m_multi_nozzle_process = rhs.m_multi_nozzle_process;
    m_multi_nozzle_targets = rhs.m_multi_nozzle_targets;
    m_multi_nozzle_filaments = rhs.m_multi_nozzle_filaments;
    m_multi_nozzle_mapping = rhs.m_multi_nozzle_mapping;
    m_multi_nozzle_flows = rhs.m_multi_nozzle_flows;
    m_preserve_project_filament_mapping = rhs.m_preserve_project_filament_mapping;
    m_project_filament_mapping_pending = rhs.m_project_filament_mapping_pending;
    m_pending_filament_mapping_mode = rhs.m_pending_filament_mapping_mode;
    m_has_project_def = rhs.m_has_project_def;
    m_is_belt_project = rhs.m_is_belt_project;
    vendors             = rhs.vendors;
    obsolete_presets    = rhs.obsolete_presets;
    m_errors            = rhs.m_errors;
    mixed_filaments     = rhs.mixed_filaments;
    texture_mapping     = rhs.texture_mapping;
    texture_mapping_global_settings = rhs.texture_mapping_global_settings;

    // Adjust Preset::vendor pointers to point to the copied vendors map.
    prints       .update_vendor_ptrs_after_copy(this->vendors);
    sla_prints   .update_vendor_ptrs_after_copy(this->vendors);
    filaments    .update_vendor_ptrs_after_copy(this->vendors);
    sla_materials.update_vendor_ptrs_after_copy(this->vendors);
    printers     .update_vendor_ptrs_after_copy(this->vendors);

    return *this;
}

void PresetBundle::reset(bool delete_files)
{
    m_last_filament_id_remap.clear();
    m_last_filament_palette_append = {};
    m_project_nozzle_printer.clear();
    m_nozzle_project_sources.clear();
    m_nozzle_printer_switch_states.clear();
    m_nozzle_printer_edits.clear();
    m_extruder_mode_drafts.clear();
    m_nozzle_process_edits.clear();
    m_nozzle_filament_edits.clear();
    m_single_nozzle_printer.clear();
    m_single_nozzle_process.clear();
    m_single_nozzle_targets.clear();
    m_single_nozzle_filaments.clear();
    m_single_nozzle_mapping.clear();
    m_single_nozzle_flows.clear();
    m_multi_nozzle_printer.clear();
    m_multi_nozzle_process.clear();
    m_multi_nozzle_targets.clear();
    m_multi_nozzle_filaments.clear();
    m_multi_nozzle_mapping.clear();
    m_multi_nozzle_flows.clear();
    m_project_filament_mapping_pending = false;
    project_config.erase("filament_replacement_pending");
    // Calibration selections point into the collections being replaced.
    calibrate_printer = nullptr;
    calibrate_filaments.clear();
    // Clear the existing presets, delete their respective files.
    this->vendors.clear();
    this->prints       .reset(delete_files);
    this->sla_prints   .reset(delete_files);
    this->filaments    .reset(delete_files);
    this->sla_materials.reset(delete_files);
    this->printers     .reset(delete_files);
    // BBS: filament_presets is load from project config, not handled here
    //this->filament_presets.clear();
    if (this->filament_presets.empty())
        this->filament_presets.emplace_back(this->filaments.get_selected_preset_name());
    this->obsolete_presets.prints.clear();
    this->obsolete_presets.sla_prints.clear();
    this->obsolete_presets.filaments.clear();
    this->obsolete_presets.sla_materials.clear();
    this->obsolete_presets.printers.clear();
}

void PresetBundle::setup_directories()
{
    boost::filesystem::path data_dir = boost::filesystem::path(Slic3r::data_dir());
    //BBS: change directoties by design
    std::initializer_list<boost::filesystem::path> paths = {
        data_dir,
        data_dir / "ota",
		data_dir / PRESET_SYSTEM_DIR,
        data_dir / PRESET_USER_DIR,
        // Store the print/filament/printer presets at the same location as the upstream Slic3r.
        //data_dir / PRESET_SYSTEM_DIR / PRESET_PRINT_NAME,
        //data_dir / PRESET_SYSTEM_DIR / PRESET_FILAMENT_NAME,
        //data_dir / PRESET_SYSTEM_DIR / PRESET_PRINTER_NAME
    };
    for (const boost::filesystem::path &path : paths) {
		boost::filesystem::path subdir = path;
        subdir.make_preferred();
        if (! boost::filesystem::is_directory(subdir) &&
            ! boost::filesystem::create_directory(subdir)) {
            if (boost::filesystem::is_directory(subdir)) {
                BOOST_LOG_TRIVIAL(warning) << boost::format("creating directory %1% failed, maybe created by other instance, go on!")%subdir.string();
            }
            else
                throw Slic3r::RuntimeError(std::string("Unable to create directory ") + subdir.string());
        }
    }
}

// recursively copy all files and dirs in from_dir to to_dir
static void copy_dir(const boost::filesystem::path& from_dir, const boost::filesystem::path& to_dir)
{
    if(!boost::filesystem::is_directory(from_dir))
        return;
    // i assume to_dir.parent surely exists
    if (!boost::filesystem::is_directory(to_dir))
        boost::filesystem::create_directory(to_dir);
    for (auto& dir_entry : boost::filesystem::directory_iterator(from_dir)) {
        if (!boost::filesystem::is_directory(dir_entry.path())) {
            std::string em;
            CopyFileResult cfr = copy_file(dir_entry.path().string(), (to_dir / dir_entry.path().filename()).string(), em, false);
            if (cfr != SUCCESS) {
                BOOST_LOG_TRIVIAL(error) << "Error when copying files from " << from_dir << " to " << to_dir << ": " << em;
            }
        } else {
            copy_dir(dir_entry.path(), to_dir / dir_entry.path().filename());
        }
    }
}

void PresetBundle::copy_files(const std::string& from)
{
    boost::filesystem::path data_dir = boost::filesystem::path(Slic3r::data_dir());
    // list of searched paths based on current directory system in setup_directories()
    // do not copy cache and snapshots
    boost::filesystem::path from_data_dir = boost::filesystem::path(from);
    //BBS: change directoties by design
    std::initializer_list<boost::filesystem::path> from_dirs= {
        //from_data_dir / "vendor",
        // Store the print/filament/printer presets at the same location as the upstream Slic3r.
        from_data_dir / PRESET_PRINT_NAME,
        from_data_dir / PRESET_FILAMENT_NAME,
        from_data_dir / PRESET_PRINTER_NAME
    };
    // copy recursively all files
    //BBS: change directoties by design
    for (const boost::filesystem::path& from_dir : from_dirs) {
        copy_dir(from_dir, data_dir /"old"/from_dir.filename());
    }
}

PresetsConfigSubstitutions PresetBundle::load_presets(AppConfig &config, ForwardCompatibilitySubstitutionRule substitution_rule,
                                                      const PresetPreferences& preferred_selection/* = PresetPreferences()*/)
{
    // Loading the first vendor replaces the printer collection.
    const bool reloading_printer = !printers.get_edited_preset().is_default;
    const PrinterSelection previous_printer = printer_selection(reloading_printer);
    const auto previous_bundle = previous_printer.installed_nozzles.empty() ? nullptr : std::make_unique<PresetBundle>(*this);

    // First load the vendor specific system presets.
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, substitution_rule %1%, preferred printer_model_id %2%")%substitution_rule%preferred_selection.printer_model_id;
    //BBS: change system config to json
    std::tie(substitutions, errors_cummulative) = this->load_system_presets_from_json(substitution_rule);

    m_curPrinterPresetName  = config.get("presets", PRESET_PRINTER_NAME);
    m_curFilamentPresetName = config.get("presets", PRESET_FILAMENT_NAME);
    m_curProcessPresetName = config.get("presets", PRESET_PRINT_NAME);

    // BBS load preset from user's folder, load system default if
    // BBS: change directories by design
    std::string dir_user_presets = config.get("preset_folder");
    if (dir_user_presets.empty()) {
        load_user_presets(DEFAULT_USER_FOLDER_NAME, substitution_rule);
    } else {
        load_user_presets(dir_user_presets, substitution_rule);
    }
    this->load_user_printer_state(config);

    this->update_multi_material_filament_presets();
    this->update_compatible(PresetSelectCompatibleType::Never);

    if (load_selections(config, preferred_selection, reloading_printer ? &previous_printer : nullptr, previous_bundle.get()))
        set_calibrate_printer("");

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" finished, returned substitutions %1%")%substitutions.size();
    return substitutions;
}

namespace {

bool same_profile_option(const ConfigOption *a, const ConfigOption *b)
{
    return (!a && !b) || (a && b && a->type() == b->type() && *a == *b);
}

// Three-way merge: new defaults win except where the user edited the old defaults.
// Merge equal-sized vectors per element, so edits to one nozzle do not mask updates
// to the other nozzles. A changed vector layout requires a project boundary.
bool merge_profile_edits(const DynamicPrintConfig &base, const DynamicPrintConfig &edited,
                         DynamicPrintConfig &target, std::string &reason)
{
    for (const std::string &key : edited.keys()) {
        const ConfigOption *old_value = base.option(key);
        const ConfigOption *user_value = edited.option(key);
        if (same_profile_option(old_value, user_value))
            continue;
        ConfigOption *new_value = target.option(key);
        if (!new_value || new_value->type() != user_value->type()) {
            reason = "Edited option removed or changed type: " + key;
            return false;
        }
        if (same_profile_option(old_value, new_value) || user_value->is_scalar()) {
            target.set_key_value(key, user_value->clone());
            continue;
        }
        const auto *old_vector = dynamic_cast<const ConfigOptionVectorBase *>(old_value);
        const auto *user_vector = dynamic_cast<const ConfigOptionVectorBase *>(user_value);
        auto *new_vector = dynamic_cast<ConfigOptionVectorBase *>(new_value);
        if (!old_vector || old_value->type() != user_value->type() ||
            old_vector->size() != user_vector->size() || old_vector->size() != new_vector->size()) {
            reason = "Edited vector layout changed: " + key;
            return false;
        }
        for (size_t i = 0; i < old_vector->size(); ++i) {
            std::unique_ptr<ConfigOption> probe(old_value->clone());
            static_cast<ConfigOptionVectorBase *>(probe.get())->set_at(user_value, i, i);
            if (*probe != *old_value)
                new_vector->set_at(user_value, i, i);
        }
    }
    return true;
}

// Nozzle switches cache complete editors, including defaults the user never changed.
bool merge_cached_nozzle_edits(const PresetCollection &previous, const PresetCollection &next,
                              std::map<std::string, DynamicPrintConfig> &edits, std::string &reason)
{
    for (auto it = edits.begin(); it != edits.end();) {
        const Preset *old = previous.find_preset_baseline(it->first);
        if (!old || it->first == previous.get_selected_preset_name() || old->config == it->second) {
            // The active editor has already been merged separately.
            it = edits.erase(it);
            continue;
        }
        const Preset *replacement = next.find_preset_baseline(it->first);
        if (!replacement) {
            reason = "Edited nozzle preset removed: " + it->first;
            return false;
        }
        DynamicPrintConfig merged = replacement->config;
        if (!merge_profile_edits(old->config, it->second, merged, reason))
            return false;
        it->second = std::move(merged);
        ++it;
    }
    return true;
}

bool restore_profile_edits(const PresetCollection &previous, PresetCollection &next, std::string &reason)
{
    // Project/external presets are not on disk. Keep their explicit values and
    // metadata, including unselected materials used by the current project.
    for (const Preset &preset : previous.get_presets()) {
        if (preset.is_project_embedded || preset.is_external) {
            Preset &restored = next.load_preset(preset.file, preset.name, preset.config, false);
            restored = preset;
            restored.vendor = nullptr;
        }
    }
    const std::string &name = previous.get_selected_preset().name;
    if (!next.find_preset(name, false, true)) {
        reason = "Active preset removed: " + name;
        return false;
    }
    next.select_preset_by_name(name, true);
    if (!merge_profile_edits(previous.get_selected_preset().config,
                             previous.get_edited_preset().config,
                             next.get_edited_preset().config, reason))
        return false;
    next.update_dirty();
    return true;
}

} // namespace

bool PresetBundle::apply_profile_update(const PresetBundle &updated, std::string &reason)
{
    reason.clear();
    if (printers.get_edited_preset().printer_technology() != ptFFF ||
        calibrate_printer != nullptr || !calibrate_filaments.empty()) {
        reason = "Active technology or calibration requires a project boundary";
        return false;
    }
    PresetBundle candidate(*this);
    candidate.vendors = updated.vendors;
    candidate.obsolete_presets = updated.obsolete_presets;
    candidate.printers = updated.printers;
    candidate.prints = updated.prints;
    candidate.filaments = updated.filaments;
    candidate.sla_prints = updated.sla_prints;
    candidate.sla_materials = updated.sla_materials;
    candidate.sla_prints.m_owner = &candidate;
    candidate.sla_materials.m_owner = &candidate;
    candidate.sla_prints.update_vendor_ptrs_after_copy(candidate.vendors);
    candidate.sla_materials.update_vendor_ptrs_after_copy(candidate.vendors);
    candidate.printers.m_owner = &candidate;
    candidate.prints.m_owner = &candidate;
    candidate.filaments.m_owner = &candidate;
    candidate.printers.update_vendor_ptrs_after_copy(candidate.vendors);
    candidate.prints.update_vendor_ptrs_after_copy(candidate.vendors);
    candidate.filaments.update_vendor_ptrs_after_copy(candidate.vendors);
    if (!restore_profile_edits(printers, candidate.printers, reason) ||
        !restore_profile_edits(prints, candidate.prints, reason) ||
        !restore_profile_edits(filaments, candidate.filaments, reason) ||
        !merge_cached_nozzle_edits(printers, candidate.printers, candidate.m_nozzle_printer_edits, reason) ||
        !merge_cached_nozzle_edits(prints, candidate.prints, candidate.m_nozzle_process_edits, reason) ||
        !merge_cached_nozzle_edits(filaments, candidate.filaments, candidate.m_nozzle_filament_edits, reason))
        return false;

    // Compare both defaults and edited values. User edits must not hide a change
    // to the physical layout in the new printer profile.
    for (const char *key : {"printer_technology", "printer_model", "nozzle_diameter",
                           "extruder_type", "extruder_variant_list"}) {
        if (!same_profile_option(printers.get_selected_preset().config.option(key),
                                 candidate.printers.get_selected_preset().config.option(key)) ||
            !same_profile_option(printers.get_edited_preset().config.option(key),
                                 candidate.printers.get_edited_preset().config.option(key))) {
            reason = std::string("Printer layout changed: ") + key;
            return false;
        }
    }
    for (const std::string &name : filament_presets) {
        if (!candidate.filaments.find_preset(name)) {
            reason = "Project filament removed: " + name;
            return false;
        }
    }
    candidate.update_system_maps();
    candidate.update_compatible(PresetSelectCompatibleType::Never);
    for (const std::string &name : filament_presets) {
        const Preset *previous = filaments.find_preset(name);
        const Preset *next = candidate.filaments.find_preset(name);
        if (previous && previous->is_compatible && !next->is_compatible) {
            reason = "Project filament compatibility changed: " + name;
            return false;
        }
    }
    if ((prints.get_edited_preset().is_compatible && !candidate.prints.get_edited_preset().is_compatible) ||
        (filaments.get_edited_preset().is_compatible && !candidate.filaments.get_edited_preset().is_compatible)) {
        reason = "Active preset compatibility changed";
        return false;
    }
    *this = candidate;
    return true;
}

//BBS: add function to generate differed preset for save
//the pointer should be freed by the caller
Preset* PresetBundle::get_preset_differed_for_save(Preset& preset)
{
    PresetCollection* preset_collection;

    switch(preset.type) {
        case Preset::TYPE_PRINT:
            preset_collection = &(this->prints);
            break;
        case Preset::TYPE_PRINTER:
            preset_collection = &(this->printers);
            break;
        case Preset::TYPE_FILAMENT:
            preset_collection = &(this->filaments);
            break;
        default:
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" invalid type %1%, return directly")%preset.type;
            return nullptr;
    }

    return preset_collection->get_preset_differed_for_save(preset);
}

int PresetBundle::get_differed_values_to_update(Preset& preset, std::map<std::string, std::string>& key_values)
{
    PresetCollection* preset_collection;

    switch(preset.type) {
        case Preset::TYPE_PRINT:
            preset_collection = &(this->prints);
            break;
        case Preset::TYPE_PRINTER:
            preset_collection = &(this->printers);
            break;
        case Preset::TYPE_FILAMENT:
            preset_collection = &(this->filaments);
            break;
        default:
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" invalid type %1%, return directly")%preset.type;
            return -1;
    }

    return preset_collection->get_differed_values_to_update(preset, key_values);
}

//BBS: get vendor's current version
Semver PresetBundle::get_vendor_profile_version(std::string vendor_name)
{
    Semver result_ver;

    auto vendor_profile = vendors.find(vendor_name);
    if (vendor_profile != vendors.end()) {
        result_ver = vendor_profile->second.config_version;
    }

    return result_ver;
}
//BBS: vendor (brand) of the selected printer preset. User and project presets carry no vendor of
//their own, the parent chain is walked until a system preset with a vendor profile is found.
std::string PresetBundle::get_selected_printer_vendor_name() const
{
    const PresetWithVendorProfile printer = this->printers.get_edited_preset_with_vendor_profile();
    return printer.vendor != nullptr ? printer.vendor->name : std::string();
}

//BBS: parameter package version of the selected printer preset, written into the G-code header
std::string PresetBundle::get_selected_printer_profile_version() const
{
    const Preset &printer_preset = this->printers.get_edited_preset();
    const auto   *nozzle_opt     = printer_preset.config.option<ConfigOptionFloats>("nozzle_diameter");
    if (nozzle_opt == nullptr || nozzle_opt->values.empty())
        return std::string();

    return get_printer_profile_show_version(this->get_selected_printer_vendor_name(),
                                            printer_preset.config.opt_string("printer_model"),
                                            nozzle_opt->values.front());
}

std::string toUpperCase(const std::string& str) {
    std::string result = str;
    std::transform(result.begin(), result.end(), result.begin(),
        [](unsigned char c) { return std::toupper(c); });
    return result;
}
VendorType PresetBundle::get_current_vendor_type()
{
    auto        t      = VendorType::VendorType_Unknown;
    auto        config = &printers.get_edited_preset().config;
    std::string vendor_name;
    for (auto vendor_profile : vendors) {
        for (auto vendor_model : vendor_profile.second.models)
            if (vendor_model.name == config->opt_string("printer_model")) {
                vendor_name = vendor_profile.first;
                break;
            }
    }
    
    if(vendor_name.empty())
    {
        if(boost::starts_with(config->opt_string("printer_model"), "Creality"))
            vendor_name = "Creality";
        if(boost::starts_with(config->opt_string("printer_model"), "Bambu"))
            vendor_name = "BBL";
        if(boost::starts_with(config->opt_string("printer_model"), "SPARKX"))
            vendor_name = "SPARKX";
        if(boost::starts_with(config->opt_string("printer_model"), "sparkx"))
            vendor_name = "SPARKX";
    }

    if (!vendor_name.empty())
    {
        if(vendor_name.compare("BBL") == 0)
            t = VendorType::Marlin_BBL;
        else if (vendor_name.compare("Creality") == 0)
            t = VendorType::Creality;
        else if (toUpperCase(vendor_name).compare("SPARKX") == 0)
            t = VendorType::Creality;
    }
#ifdef CUSTOMIZED
    //定制的 平台板渲染，直接用cx的。  custom,texture,smmoth
    t = VendorType::Creality;
#endif
    return t;
}

bool PresetBundle::is_bbl_vendor() { 
    auto tp = get_current_vendor_type();
    return tp == VendorType::Marlin_BBL; 
}

bool PresetBundle::is_cx_vendor()
{
    auto tp = get_current_vendor_type();
    return tp == VendorType::Creality;
}

bool PresetBundle::use_bbl_network()
{
    const auto* use_host = printers.get_edited_preset().config.option<ConfigOptionBool>("bbl_use_printhost");
    return is_bbl_vendor() && !(use_host && use_host->value);
}

bool PresetBundle::use_bbl_device_tab() {
    if (!is_bbl_vendor()) {
        return false;
    }

    if (use_bbl_network()) {
        return true;
    }

    return PrintHostConfig::webui(printers.get_edited_preset().config).empty();
}

//BBS: load project embedded presets
void PresetBundle::migrate_preset_references(DynamicPrintConfig &config) const
{
    if (auto *model = config.option<ConfigOptionString>("printer_model")) {
        if (model->value == "Creality F039" &&
            printers.canonical_preset_name("Creality F039 0.4 nozzle") == "Creality K3")
            model->value = "Creality K3";
    }
    for (const char *key : {"compatible_printers", "print_compatible_printers"})
        if (auto *names = config.option<ConfigOptionStrings>(key))
            for (std::string &name : names->values)
                name = printers.canonical_preset_name(name);
    if (auto *name = config.option<ConfigOptionString>("default_print_profile"))
        name->value = prints.canonical_preset_name(name->value);
    if (auto *names = config.option<ConfigOptionStrings>("default_filament_profile"))
        for (std::string &name : names->values)
            name = filaments.canonical_preset_name(name);
}

namespace {

void validate_nozzle_project_values(const DynamicPrintConfig &config);

// Portable projects exclude these connection values in both the combined
// config and embedded sources. Other host options remain ordinary parameters.
constexpr const char *project_connection_options[] = {
    "print_host", "print_host_webui", "printhost_apikey", "printhost_cafile",
    "printhost_user", "printhost_password", "printhost_port"
};

bool is_project_connection_option(const std::string &key)
{
    for (const char *option : project_connection_options)
        if (key == option)
            return true;
    return false;
}

void clear_project_connection_options(DynamicPrintConfig &config)
{
    for (const char *key : project_connection_options)
        config.erase(key);
}

bool is_nozzle_project_source_metadata(const std::string &key)
{
    return key == "filament_self_index" || key == "compatible_printers" || key == "compatible_prints" ||
           key == "compatible_printers_condition" || key == "compatible_prints_condition" || key == "inherits";
}

// A missing slicing setting can use its preset default. Hardware identities,
// row selectors and material restrictions describe how to interpret the table.
bool can_default_nozzle_project_setting(NozzleParameterTable table, NozzleTypeParameterStorage storage,
                                        const std::string &key, const ConfigOption &preset_default)
{
    switch (storage) {
    case NozzleTypeParameterStorage::Type:
    case NozzleTypeParameterStorage::TypeAndMode:
        return true;
    case NozzleTypeParameterStorage::Common: {
        if (table == NozzleParameterTable::Printer)
            return key != "printer_model" && key != "printer_variant" && key != "printer_technology" &&
                   key != "silent_mode" && key != "machine_limits_per_nozzle";
        const auto &constraints = filament_constraint_keys();
        return table != NozzleParameterTable::Filament ||
               (key != "filament_type" && key != "filament_diameter" &&
                std::find(constraints.begin(), constraints.end(), key) == constraints.end());
    }
    case NozzleTypeParameterStorage::Other: {
        // The filament aggregate stores one value per slot for ordinary non-type vectors.
        const auto *values = dynamic_cast<const ConfigOptionVectorBase *>(&preset_default);
        return table == NozzleParameterTable::Filament && values != nullptr && values->size() == 1;
    }
    default:
        return false;
    }
}

void complete_nozzle_project_preset(DynamicPrintConfig &config, const PresetCollection &collection, NozzleParameterTable table)
{
    DynamicPrintConfig defaults = collection.default_preset().config;
    prepare_nozzle_type_parameter_defaults(defaults, table, &config);
    for (const std::string &key : defaults.keys()) {
        if (config.has(key) || is_nozzle_project_source_metadata(key) || is_project_connection_option(key))
            continue;
        const ConfigOption &value = *defaults.option(key);
        if (can_default_nozzle_project_setting(table, nozzle_type_parameter_storage(table, key), key, value))
            config.set_key_value(key, value.clone());
    }
}

bool same_nozzle_project_filament_baseline(const Preset &existing, const Preset &source, const PresetCollection &filaments)
{
    if (!has_nozzle_type_parameters(existing.config) || existing.filament_id != source.filament_id)
        return false;
    if (existing.config.keys() == source.config.keys())
        return existing.config.diff(source.config).empty();
    // An installed project baseline includes defaults introduced since the archive was written.
    DynamicPrintConfig baseline = source.config;
    complete_nozzle_project_preset(baseline, filaments, NozzleParameterTable::Filament);
    return existing.config.keys() == baseline.keys() && existing.config.diff(baseline).empty();
}

bool can_reuse_nozzle_project_filament(const Preset &existing, const Preset &source, const PresetCollection &filaments)
{
    if (!has_nozzle_type_parameters(existing.config) || existing.filament_id.empty() ||
        source.filament_id.empty() || existing.filament_id != source.filament_id)
        return false;
    // Local resources remain the reset baseline even if their version changed.
    // A previous project's source is reusable only when its archived baseline matches.
    return !existing.is_project_embedded || same_nozzle_project_filament_baseline(existing, source, filaments);
}

void append_system_nozzle_rows(const PresetBundle &system_rows, const Preset &preset,
                              DynamicPrintConfig &config, NozzleParameterTable table)
{
    const char *row_key = nozzle_type_parameter_key(table);
    if (!config.has(row_key))
        return;
    const PresetCollection &collection = table == NozzleParameterTable::Printer ? system_rows.printers :
                                         table == NozzleParameterTable::Process ? system_rows.prints : system_rows.filaments;
    const auto find_baseline = [&](const std::string &name) {
        return collection.find_preset_baseline(collection.canonical_preset_name(name));
    };
    const Preset *baseline = find_baseline(preset.name);
    if (baseline == nullptr || !baseline->is_system) {
        // Embedded files are flattened. The aggregate retains the project's explicit parent.
        const auto *parent = config.option<ConfigOptionString>("inherits");
        std::string name = parent == nullptr ? std::string() : parent->value;
        std::set<std::string> visited{preset.name};
        while (!name.empty() && visited.insert(name).second) {
            baseline = find_baseline(name);
            if (baseline == nullptr || baseline->is_system)
                break;
            name = baseline->inherits();
        }
    }
    if (baseline == nullptr || !baseline->is_system || baseline->is_project_embedded)
        return;
    if (preset.vendor && baseline->vendor && preset.vendor->id != baseline->vendor->id)
        return;
    const auto *rows = baseline->config.option<ConfigOptionStrings>(row_key);
    if (rows == nullptr || rows->empty())
        return;
    if (table == NozzleParameterTable::Printer) {
        for (const char *key : {"printer_model", "printer_variant"}) {
            const auto *project = config.option<ConfigOptionString>(key);
            const auto *system = baseline->config.option<ConfigOptionString>(key);
            if (project == nullptr || project->value.empty() || system == nullptr || project->value != system->value)
                return;
        }
    } else {
        if (table == NozzleParameterTable::Filament && (preset.filament_id.empty() || preset.filament_id != baseline->filament_id))
            return;
        const auto *project = config.option<ConfigOptionStrings>("compatible_printers");
        const auto *system = baseline->config.option<ConfigOptionStrings>("compatible_printers");
        const auto *project_condition = config.option<ConfigOptionString>("compatible_printers_condition");
        const auto *system_condition = baseline->config.option<ConfigOptionString>("compatible_printers_condition");
        if (system_condition && !system_condition->value.empty() &&
            (project_condition == nullptr || project_condition->value != system_condition->value))
            return;
        if (project == nullptr || project->empty()) {
            if ((system != nullptr && !system->empty()) || system_condition == nullptr || system_condition->value.empty())
                return;
        } else if (system == nullptr || !std::all_of(project->values.begin(), project->values.end(), [&](const std::string &name) {
                       return std::find(system->values.begin(), system->values.end(), name) != system->values.end();
                   })) {
            return;
        }
    }
    append_missing_nozzle_type_rows(config, baseline->config, table, rows->values);
}

} // namespace

PresetsConfigSubstitutions PresetBundle::load_project_embedded_presets(std::vector<Preset*> project_presets, ForwardCompatibilitySubstitutionRule substitution_rule)
{
    PresetBundle prepared(*this);
    auto substitutions = prepared.load_project_embedded_presets_impl(std::move(project_presets), substitution_rule, *this);
    *this = prepared;
    return substitutions;
}

PresetsConfigSubstitutions PresetBundle::load_project_embedded_presets_in_place(
    std::vector<Preset*> project_presets, ForwardCompatibilitySubstitutionRule substitution_rule)
{
    // Typed presets need an unchanged source for append_system_nozzle_rows().
    // Legacy presets never read system_rows, so the temporary bundle can serve both roles.
    if (std::any_of(project_presets.begin(), project_presets.end(), [](const Preset *preset) {
            return has_nozzle_type_parameters(preset->config);
        }))
        return load_project_embedded_presets(std::move(project_presets), substitution_rule);

    return load_project_embedded_presets_impl(std::move(project_presets), substitution_rule, *this);
}

PresetsConfigSubstitutions PresetBundle::load_project_embedded_presets_impl(std::vector<Preset*> project_presets,
                                                                              ForwardCompatibilitySubstitutionRule substitution_rule,
                                                                              const PresetBundle &system_rows)
{
    m_project_nozzle_printer.clear();
    m_nozzle_project_sources.clear();
    m_nozzle_printer_switch_states.clear();
    m_nozzle_printer_edits.clear();
    m_extruder_mode_drafts.clear();
    m_nozzle_process_edits.clear();
    m_nozzle_filament_edits.clear();
    m_single_nozzle_printer.clear();
    m_single_nozzle_process.clear();
    m_multi_nozzle_printer.clear();
    m_multi_nozzle_process.clear();
    invalidate_nozzle_mode_selection_snapshots();
    std::vector<Preset*> legacy_presets;
    std::set<std::pair<int, std::string>> loaded_types;
    for (Preset *preset : project_presets) {
        if (!has_nozzle_type_parameters(preset->config)) {
            migrate_preset_references(preset->config);
            legacy_presets.push_back(preset);
            continue;
        }
        if (preset->name.empty() || !loaded_types.emplace(int(preset->type), preset->name).second)
            throw ConfigurationError("Duplicate or unnamed type project preset");
        PresetCollection *collection = nullptr;
        std::map<std::string, DynamicPrintConfig> *edits = nullptr;
        NozzleParameterTable table = NozzleParameterTable::Printer;
        if (preset->type == Preset::TYPE_PRINTER) {
            collection = &printers; edits = &m_nozzle_printer_edits;
        } else if (preset->type == Preset::TYPE_PRINT) {
            collection = &prints; edits = &m_nozzle_process_edits; table = NozzleParameterTable::Process;
        } else if (preset->type == Preset::TYPE_FILAMENT) {
            collection = &filaments; edits = &m_nozzle_filament_edits; table = NozzleParameterTable::Filament;
        } else {
            throw ConfigurationError("Unsupported type project preset category");
        }
        if (!preset->inherits().empty())
            throw ConfigurationError("Type project presets must contain resolved complete tables");
        DynamicPrintConfig complete = preset->config;
        clear_project_connection_options(complete);
        if (table == NozzleParameterTable::Printer)
            complete.erase("wait_for_temperature_after_toolchange");
        else if (table == NozzleParameterTable::Process)
            for (const char *key : {"material_flow_dependent_temperature", "material_flow_temp_graph", "purge_in_prime_tower"})
                complete.erase(key);
        validate_nozzle_type_parameter_table(complete, table);
        validate_nozzle_project_values(complete);
        if (table == NozzleParameterTable::Filament)
            validate_filament_constraint_cardinality(complete, 1);
        Preset source = *preset;
        source.config = complete;
        source.vendor = nullptr;
        const auto source_key = std::make_pair(source.type, source.name);
        // Keep the original keys for aggregate integrity checks. Editable presets, including
        // inactive project materials, need today's defaults when selected or reset later.
        m_nozzle_project_sources.emplace(source_key, std::move(source));
        complete_nozzle_project_preset(complete, *collection, table);
        auto &editable = (*edits)[preset->name];
        editable = complete;
        append_system_nozzle_rows(system_rows, *preset, editable, table);
        Preset *existing = collection->find_preset_baseline(preset->name);
        if (existing != nullptr && preset->type == Preset::TYPE_FILAMENT &&
            !can_reuse_nozzle_project_filament(*existing, m_nozzle_project_sources.at(source_key), filaments))
            throw ConfigurationError("Conflicting project material requires restoring its configuration and sources together: " + preset->name);
        if (existing != nullptr && !has_nozzle_type_parameters(existing->config))
            throw ConfigurationError("Project preset conflicts with a different parameter format: " + preset->name);
        if (existing == nullptr) {
            DynamicPrintConfig source = complete;
            existing = &collection->load_preset("", preset->name, std::move(source), false, preset->version);
            existing->is_project_embedded = true;
            existing->is_external = true;
            existing->is_system = false;
            existing->vendor = nullptr;
            existing->alias = preset->alias;
            existing->filament_id = preset->filament_id;
        }
        existing->is_visible = true;
    }
    project_presets = std::move(legacy_presets);
    // First load the vendor specific system presets.
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, substitution_rule %1%, preset toltal count %2%")%substitution_rule% project_presets.size();
    try {
        this->prints.load_project_embedded_presets(project_presets, PRESET_PRINT_NAME, substitutions, substitution_rule);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        this->filaments.load_project_embedded_presets(project_presets, PRESET_FILAMENT_NAME, substitutions, substitution_rule);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        this->printers.load_project_embedded_presets(project_presets, PRESET_PRINTER_NAME, substitutions, substitution_rule);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }

    // BBS: Initialize mixed filament presets right after loading project-embedded presets,
    // so that enabled_count() / total_filaments() are correct even if the extruder count
    // did not change (which would otherwise suppress the call in Tab.cpp).
    // Note: filament_colour in project_config may still be stale at this point; colours
    // will be refreshed by the subsequent load_config_file_config call, but the enabled
    // state and virtual-ID count will already be correct.
    this->update_multi_material_filament_presets();
    //this->update_compatible(PresetSelectCompatibleType::Never);
    if (! errors_cummulative.empty())
        throw Slic3r::RuntimeError(errors_cummulative);

    //this->load_selections(config, "");

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, returned substitutions %1%")%substitutions.size();
    return substitutions;
}

void PresetBundle::restore_nozzle_type_project(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                               const std::vector<Preset*> &presets)
{
    restore_nozzle_type_project(path, config, version, presets, nullptr);
}

void PresetBundle::restore_nozzle_type_project(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                               const std::vector<Preset*> &presets, const PresetBundle *system_rows)
{
    if (!has_nozzle_type_parameters(config))
        throw ConfigurationError("Expected a type-based nozzle project");
    for (const Preset *preset : presets)
        if (preset == nullptr)
            throw ConfigurationError("Missing embedded project preset");
    PresetBundle prepared(*this);
    DynamicPrintConfig project = config;
    std::vector<std::unique_ptr<Preset>> owned_sources;
    std::vector<Preset*> sources;
    std::set<std::pair<Preset::Type, std::string>> source_names;
    std::set<std::string> reserved_material_names;
    for (Preset *preset : presets) {
        if (preset->type == Preset::TYPE_FILAMENT)
            reserved_material_names.insert(preset->name);
        if (has_nozzle_type_parameters(preset->config)) {
            if (preset->name.empty() || !source_names.emplace(preset->type, preset->name).second)
                throw ConfigurationError("Duplicate or unnamed type project preset");
            owned_sources.emplace_back(new Preset(*preset));
            clear_project_connection_options(owned_sources.back()->config);
            sources.push_back(owned_sources.back().get());
        } else {
            sources.push_back(preset);
        }
    }
    std::map<std::string, std::string> material_names;
    std::string project_name = boost::filesystem::path(path).stem().string();
    if (project_name.empty()) project_name = "project";
    for (const auto &source : owned_sources) {
        if (source->type != Preset::TYPE_FILAMENT) continue;
        const Preset *existing = prepared.filaments.find_preset_baseline(source->name);
        if (existing == nullptr || can_reuse_nozzle_project_filament(*existing, *source, prepared.filaments)) continue;
        for (size_t index = 0;; ++index) {
            const std::string candidate = source->name + (index == 0 ? "" : "-" + std::to_string(index)) +
                                          "(" + project_name + ")";
            if (reserved_material_names.count(candidate) != 0 ||
                prepared.filaments.find_preset_baseline(candidate) != nullptr)
                continue;
            reserved_material_names.insert(candidate);
            material_names.emplace(source->name, candidate);
            break;
        }
    }
    const auto rewrite_name = [&](std::string &name) {
        const auto renamed = material_names.find(name);
        if (renamed != material_names.end()) name = renamed->second;
    };
    const auto rewrite_names = [&](DynamicPrintConfig &values, const char *key) {
        if (auto *names = values.option<ConfigOptionStrings>(key))
            for (std::string &name : names->values) rewrite_name(name);
    };
    rewrite_names(project, "filament_settings_id");
    rewrite_names(project, "default_filament_profile");
    if (auto *inherits = project.option<ConfigOptionStrings>("inherits_group")) {
        const auto *materials = project.option<ConfigOptionStrings>("filament_settings_id");
        if (materials != nullptr && inherits->size() == materials->size() + 2)
            for (size_t slot = 0; slot < materials->size(); ++slot)
                rewrite_name(inherits->values[slot + 1]);
    }
    for (const auto &source : owned_sources) {
        if (source->type == Preset::TYPE_FILAMENT) {
            rewrite_name(source->name);
            rewrite_names(source->config, "filament_settings_id");
            if (auto *inherits = source->config.option<ConfigOptionString>("inherits"))
                rewrite_name(inherits->value);
        } else if (source->type == Preset::TYPE_PRINTER) {
            rewrite_names(source->config, "default_filament_profile");
        }
    }
    const PresetBundle &row_sources = system_rows == nullptr ? *this : *system_rows;
    prepared.load_project_embedded_presets_impl(sources, ForwardCompatibilitySubstitutionRule::Disable, row_sources);
    prepared.load_nozzle_type_project_config(path, project, version, row_sources);
    *this = prepared;
}

namespace {
// Legacy single-row user filaments already name their drive and flow. Expose
// that row to an explicitly linked K3 without rewriting the original preset
// or its editor cache. A diameter-indexed table needs a separate migration.
class FilamentRecipeView
{
public:
    FilamentRecipeView(const PresetBundle &bundle, const Preset &preset)
        : FilamentRecipeView(bundle, preset, bundle.nozzle_type_filament_config(preset),
                             bundle.printers.get_edited_preset().config) {}

    FilamentRecipeView(const PresetBundle &bundle, const Preset &preset, const DynamicPrintConfig &source,
                       const DynamicPrintConfig &printer)
        : m_source(source)
    {
        if (preset.type != Preset::TYPE_FILAMENT || !preset.is_user() || preset.is_external ||
            has_nozzle_type_parameters(source) || !has_nozzle_type_parameters(printer))
            return;
        const auto *model = printer.option<ConfigOptionString>("printer_model");
        const auto *names = source.option<ConfigOptionStrings>("compatible_printers");
        const auto *types = source.option<ConfigOptionStrings>("filament_extruder_variant");
        const auto *indices = source.option<ConfigOptionInts>("filament_nozzle_variant");
        if (!model || model->value != "Creality K3" || !names || names->empty() ||
            !types || types->size() != 1 || !indices || indices->size() != 1 || indices->values.front() != 0)
            return;
        const bool linked = std::any_of(names->values.begin(), names->values.end(), [&](const std::string &name) {
            const Preset *machine = bundle.printers.find_preset_baseline(name);
            const auto *other = machine ? machine->config.option<ConfigOptionString>("printer_model") : nullptr;
            return other && other->value == model->value && has_nozzle_type_parameters(machine->config);
        });
        if (!linked)
            return;
        try {
            validate_filament_variant_table(source);
            auto &recipe = m_recipe.emplace(source);
            recipe.erase("filament_extruder_variant");
            recipe.erase("filament_nozzle_variant");
            recipe.set_key_value("filament_nozzle_types", types->clone());
            validate_nozzle_type_parameter_table(recipe, NozzleParameterTable::Filament, &printer);
        } catch (const ConfigurationError &) {
            // Keep malformed spare presets incompatible without blocking the entire menu.
            m_recipe.reset();
        }
    }

    const DynamicPrintConfig &get() const { return m_recipe ? *m_recipe : m_source; }

private:
    const DynamicPrintConfig &m_source;
    std::optional<DynamicPrintConfig> m_recipe;
};
} // namespace

//BBS: get current project embedded presets
std::vector<Preset*> PresetBundle::get_current_project_embedded_presets()
{
    const bool active_types = has_nozzle_type_parameters(printers.get_edited_preset().config);
    std::set<std::string> printer_names, process_names, filament_names;
    PresetCollection *collections[] = {&printers, &prints, &filaments};
    const auto names_for = [&](Preset::Type type) -> std::set<std::string>& {
        return type == Preset::TYPE_PRINTER ? printer_names :
               type == Preset::TYPE_PRINT ? process_names : filament_names;
    };
    if (active_types) {
        printer_names.insert(printers.get_selected_preset_name());
        process_names.insert(prints.get_selected_preset_name());
        filament_names.insert(filament_presets.begin(), filament_presets.end());
    }
    // Project-owned sources survive switching to an ordinary printer as well.
    // Merely visiting a preset in the UI does not add it to this set.
    for (const auto &entry : m_nozzle_project_sources)
        names_for(entry.first.first).insert(entry.first.second);
    for (const PresetCollection *collection : collections)
        for (const Preset &preset : collection->get_presets())
            if (preset.is_project_embedded && has_nozzle_type_parameters(preset.config))
                names_for(preset.type).insert(preset.name);
    if (active_types || !printer_names.empty() || !process_names.empty() || !filament_names.empty()) {
        const auto find_source = [&](const PresetCollection &collection, const std::string &name) -> const Preset* {
            const auto embedded = m_nozzle_project_sources.find(std::make_pair(collection.type(), name));
            if (embedded != m_nozzle_project_sources.end()) return &embedded->second;
            const Preset *source = collection.find_preset_baseline(name);
            if (source == nullptr) throw ConfigurationError("Missing project source preset: " + name);
            return source;
        };
        const auto current_config = [&](const PresetCollection &collection, const std::string &name,
                                        const std::map<std::string, DynamicPrintConfig> &edits) -> const DynamicPrintConfig& {
            if (name == collection.get_selected_preset_name()) return collection.get_edited_preset().config;
            const auto edited = edits.find(name);
            return edited == edits.end() ? find_source(collection, name)->config : edited->second;
        };
        const std::string active_model = printer_model_identity(printers.get_edited_preset());
        const auto add_machines = [&](const DynamicPrintConfig &config) {
            const ConfigOption *option = config.option("compatible_printers");
            const auto *names = dynamic_cast<const ConfigOptionStrings *>(option);
            if (option != nullptr && names == nullptr)
                throw ConfigurationError("compatible_printers: expected a list of preset names");
            if (names != nullptr && !names->empty()) {
                for (const std::string &name : names->values) {
                    const Preset *machine = printers.find_preset_baseline(name);
                    if (machine != nullptr && has_nozzle_type_parameters(machine->config) &&
                        printer_model_identity(*machine) == active_model)
                        printer_names.insert(name);
                }
            } else {
                // Conditions need the authored diameter contexts even on a machine
                // without local resources. Only source baselines are added here.
                for (const Preset &machine : printers.get_presets())
                    if (!machine.is_default && has_nozzle_type_parameters(machine.config) &&
                        printer_model_identity(machine) == active_model)
                        printer_names.insert(machine.name);
            }
        };
        for (const std::string &name : filament_names)
            add_machines(current_config(filaments, name, m_nozzle_filament_edits));
        for (const std::string &name : process_names)
            add_machines(current_config(prints, name, m_nozzle_process_edits));

        std::vector<std::unique_ptr<Preset>> owned;
        const auto append_sources = [&](PresetCollection &collection, const std::set<std::string> &names,
                                        const std::map<std::string, DynamicPrintConfig> &edits) {
            for (const std::string &name : names) {
                const Preset *source = find_source(collection, name);
                const bool project_owned = source->is_project_embedded ||
                    m_nozzle_project_sources.count(std::make_pair(source->type, name)) != 0;
                const bool active = active_types && (source->type == Preset::TYPE_FILAMENT
                    ? std::find(filament_presets.begin(), filament_presets.end(), name) != filament_presets.end()
                    : name == collection.get_selected_preset_name());
                const DynamicPrintConfig &current = active || project_owned
                    ? current_config(collection, name, edits) : source->config;
                std::unique_ptr<Preset> copy(new Preset(*source));
                // The main config owns current values. Embed the source baseline for active presets;
                // inactive project-owned presets keep their values in their existing embedded file.
                if (!active) copy->config = current;
                if (active && source->type == Preset::TYPE_FILAMENT && !has_nozzle_type_parameters(source->config)) {
                    const FilamentRecipeView baseline(*this, *source, source->config, printers.get_edited_preset().config);
                    copy->config = baseline.get();
                }
                // Per-preset compatibility lists cannot be flattened into the combined main config.
                for (const char *key : {"compatible_printers", "compatible_prints"})
                    if (const ConfigOption *option = current.option(key))
                        copy->config.set_key_value(key, option->clone());
                if (copy->type == Preset::TYPE_PRINT)
                    for (const char *key : {"material_flow_dependent_temperature", "material_flow_temp_graph", "purge_in_prime_tower"})
                        copy->config.erase(key);
                // Embedded identities must match the source name even when the
                // baseline leaves its settings ID empty.
                if (copy->type == Preset::TYPE_PRINTER)
                    copy->config.opt_string("printer_settings_id", true) = copy->name;
                else if (copy->type == Preset::TYPE_PRINT)
                    copy->config.opt_string("print_settings_id", true) = copy->name;
                else if (copy->type == Preset::TYPE_FILAMENT)
                    copy->config.option<ConfigOptionStrings>("filament_settings_id", true)->values = {copy->name};
                copy->config.set_key_value("inherits", new ConfigOptionString());
                clear_project_connection_options(copy->config);
                copy->config.erase("process_variant_source_indices");
                copy->is_project_embedded = true;
                copy->is_external = true;
                copy->is_system = false;
                copy->vendor = nullptr;
                owned.push_back(std::move(copy));
            }
        };
        append_sources(printers, printer_names, m_nozzle_printer_edits);
        append_sources(prints, process_names, m_nozzle_process_edits);
        append_sources(filaments, filament_names, m_nozzle_filament_edits);
        // Ordinary embedded presets retain their established serialization path.
        for (PresetCollection *collection : collections)
            for (Preset *preset : collection->get_project_embedded_presets()) {
                std::unique_ptr<Preset> copy(preset);
                // The serialized diff may omit its unchanged type identity. Inspect the source.
                const Preset *source = collection->find_preset(copy->name, false);
                if (source != nullptr && !has_nozzle_type_parameters(source->config))
                    owned.push_back(std::move(copy));
            }
        std::vector<Preset*> result;
        for (auto &preset : owned) result.push_back(preset.release());
        return result;
    }
    std::vector<Preset*> project_presets;

    project_presets = this->prints.get_project_embedded_presets();

    auto filament_presets = this->filaments.get_project_embedded_presets();
    if (!filament_presets.empty())
        std::copy(filament_presets.begin(), filament_presets.end(), std::back_inserter(project_presets));
    auto printer_presets = this->printers.get_project_embedded_presets();
    if (!printer_presets.empty())
        std::copy(printer_presets.begin(), printer_presets.end(), std::back_inserter(project_presets));

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, returned project_presets count %1%")%project_presets.size();
    return project_presets;
}

//BBS: reset project embedded presets
void PresetBundle::reset_project_embedded_presets()
{
    project_config.erase("filament_replacement_pending");
    m_project_nozzle_printer.clear();
    m_nozzle_project_sources.clear();
    m_nozzle_printer_switch_states.clear();
    // A new project must not retain return selections or edits of removed embedded sources.
    m_nozzle_printer_edits.clear();
    m_extruder_mode_drafts.clear();
    m_nozzle_process_edits.clear();
    m_nozzle_filament_edits.clear();
    m_single_nozzle_printer.clear();
    m_single_nozzle_process.clear();
    m_multi_nozzle_printer.clear();
    m_multi_nozzle_process.clear();
    invalidate_nozzle_mode_selection_snapshots();
    std::string prefer_printer;
    Preset& current_printer = this->printers.get_selected_preset();
    const bool had_type_parameters = has_nozzle_type_parameters(current_printer.config);
    ConfigOption* inherits = current_printer.config.option("inherits");
    if (inherits) {
        prefer_printer = dynamic_cast<ConfigOptionString *>(inherits)->value;
    }
    //first printer, then filament, then print
    bool printer_reselect = this->printers.reset_project_embedded_presets();
    bool filament_reselect = this->filaments.reset_project_embedded_presets();
    bool print_reselect = this->prints.reset_project_embedded_presets();

    if (printer_reselect) {
        if (!prefer_printer.empty())
           this->printers.select_preset_by_name(prefer_printer, true);
        else
           this->printers.select_preset(this->printers.first_visible_idx());

        // A hidden parent makes select_preset_by_name fall back to the first
        // visible printer. Its tabs must not see the removed project's nozzle
        // choices or type-based process and filament presets during reset.
        if (had_type_parameters && !has_nozzle_type_parameters(printers.get_edited_preset().config)) {
            reset_project_nozzle_state_for_printer_switch();
            update_compatible(PresetSelectCompatibleType::Always, PresetSelectCompatibleType::Always, true);
            initialize_project_filament_mapping();
        } else {
            update_compatible(PresetSelectCompatibleType::Never);
        }
    }
    else if (filament_reselect || print_reselect) {
        //Preset& current_printer = this->printers.get_selected_preset();
        /*if (filament_reselect) {
            const std::vector<std::string> &prefered_filament_profiles = current_printer.config.option<ConfigOptionStrings>("default_filament_profile")->values;
            const std::string prefered_filament_profile = prefered_filament_profiles.empty() ? std::string() : prefered_filament_profiles.front();
            if (!prefered_filament_profile.empty())
               this->filaments.select_preset_by_name(prefered_filament_profile, true);
            else
               this->filaments.select_preset(this->filaments.first_visible_idx());
        }

        if (print_reselect) {
        }*/
        this->update_compatible(PresetSelectCompatibleType::Never);
    }

    //this->update_multi_material_filament_presets();

    //update filament_presets
    for (size_t i = 0; i < filament_presets.size(); ++ i)
    {
        Preset* selected_filament = this->filaments.find_preset(filament_presets[i], false);
        if (!selected_filament) {
            //it should be the project embedded presets
            Preset& current_printer = this->printers.get_selected_preset();
            const std::vector<std::string> &prefered_filament_profiles = current_printer.config.option<ConfigOptionStrings>("default_filament_profile")->values;
            const std::string prefered_filament_profile = prefered_filament_profiles.empty() ? std::string() : prefered_filament_profiles.front();
            if (!prefered_filament_profile.empty())
                filament_presets[i] = prefered_filament_profile;
            else
            filament_presets[i] = this->filaments.first_visible().name;
        }
    }

    // Recompute the process state even when no embedded preset was removed.
    // Third-party imports may have marked project-only changes as preset edits.
    this->prints.update_dirty();
}

//BBS: get bed texture for printer model
std::string PresetBundle::get_texture_for_printer_model(std::string model_name)
{
    std::string texture_name, vendor_name, out;

    for (auto vendor_profile: this->vendors)
    {
        for (auto vendor_model: vendor_profile.second.models)
        {
            if (vendor_model.name == model_name || vendor_model.id == model_name)
            {
                texture_name = vendor_model.bed_texture;
                vendor_name = vendor_profile.first;
                break;
            }
        }
    }

    // Override for Creality: SPARKX i7 and SPARKX i8 share the F022 bed, others use smooth.png.
    if (!vendor_name.empty() && vendor_name == "Creality") {
        if (model_name == "SPARKX i7" || model_name == "SPARKX i8")
            texture_name = "smooth_F022.png";
        else
            texture_name = "smooth.png";
    }

    if (!texture_name.empty())
    {
        out = Slic3r::data_dir() + "/vendor/" + vendor_name + "/" + texture_name;
        if (!boost::filesystem::exists(boost::filesystem::path(out)))
            out = Slic3r::resources_dir() + "/profiles/" + vendor_name + "/" + texture_name;
    }

    return out;
}

//BBS: get stl model for printer model
std::string PresetBundle::get_stl_model_for_printer_model(std::string model_name)
{
    std::string stl_name, vendor_name, out;

    for (auto vendor_profile: this->vendors)
    {
        for (auto vendor_model: vendor_profile.second.models)
        {
            if (vendor_model.name == model_name)
            {
                stl_name = vendor_model.bed_model;
                vendor_name = vendor_profile.first;
                break;
            }
        }
    }

    if (!boost::filesystem::exists(boost::filesystem::path(Slic3r::resources_dir() + "/profiles/" + vendor_name + "/" + stl_name))) {
        if (vendor_name.compare("Creality") == 0) {
            stl_name = "creality_k1_buildplate_model.stl";
        }
    }

    if (!stl_name.empty())
    {
        out = Slic3r::data_dir() + "/vendor/" + vendor_name + "/" + stl_name;
        if (!boost::filesystem::exists(boost::filesystem::path(out)))
            out = Slic3r::resources_dir() + "/profiles/" + vendor_name + "/" + stl_name;
    }

    return out;
}

std::string PresetBundle::get_hotend_model_for_printer_model(std::string model_name)
{
    std::string hotend_stl, vendor_name, out;

    for (auto vendor_profile: this->vendors)
    {
        for (auto vendor_model: vendor_profile.second.models)
        {
            if (vendor_model.name == model_name)
            {
                hotend_stl = vendor_model.hotend_model;
                vendor_name = vendor_profile.first;
                break;
            }
        }
    }

    if (!hotend_stl.empty())
    {
        out = Slic3r::data_dir() + "/vendor/" + vendor_name + "/" + hotend_stl;
        if (!boost::filesystem::exists(boost::filesystem::path(out)))
            out = Slic3r::resources_dir() + "/profiles/" + vendor_name + "/" + hotend_stl;
    }

    if (out.empty() ||!boost::filesystem::exists(boost::filesystem::path(out)))
        out = Slic3r::resources_dir() + "/profiles/hotend.stl";

    return out;
}

PresetsConfigSubstitutions PresetBundle::load_user_presets(std::string user, ForwardCompatibilitySubstitutionRule substitution_rule,bool userConfigPreset/* = false*/)
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << __LINE__ << " entry and user is: " << user;
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;

    fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
    if (!fs::exists(user_folder)) fs::create_directory(user_folder);

    std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/" + user;
    fs::path    folder(user_folder / user);
    if (!fs::exists(folder)) fs::create_directory(folder);

    // BBS do not load sla_print
    // BBS: change directoties by design
    try {
        std::string print_selected_preset_name = prints.get_selected_preset().name;
        if (!m_curProcessPresetName.empty() && print_selected_preset_name == "Default Setting") {
            print_selected_preset_name = m_curProcessPresetName;
        } else if (userConfigPreset && !m_curProcessPresetName.empty()) {
            print_selected_preset_name = m_curProcessPresetName;
        }
        this->prints.load_presets(dir_user_presets, PRESET_PRINT_NAME, substitutions, substitution_rule);
        prints.select_preset_by_name(print_selected_preset_name, false);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        std::string filament_selected_preset_name = filaments.get_selected_preset().name;
        if (!m_curFilamentPresetName.empty() && filament_selected_preset_name == "Default Filament") {
            filament_selected_preset_name = m_curFilamentPresetName;
        } else if (userConfigPreset && !m_curFilamentPresetName.empty()) {
            filament_selected_preset_name = m_curFilamentPresetName;
        }
        this->filaments.load_presets(dir_user_presets, PRESET_FILAMENT_NAME, substitutions, substitution_rule);
        filaments.select_preset_by_name(filament_selected_preset_name, false);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        std::string printer_selected_preset_name = printers.get_selected_preset().name;
        if (!m_curPrinterPresetName.empty() && printer_selected_preset_name == "Default Printer") {
            printer_selected_preset_name = m_curPrinterPresetName;
        } else if (userConfigPreset && !m_curPrinterPresetName.empty()) {
            printer_selected_preset_name = m_curPrinterPresetName;
        }
        this->printers.load_presets(dir_user_presets, PRESET_PRINTER_NAME, substitutions, substitution_rule);
        printers.select_preset_by_name(printer_selected_preset_name, false);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    if (!errors_cummulative.empty()) 
    {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << errors_cummulative;
    }
    this->update_multi_material_filament_presets();
    this->update_compatible(PresetSelectCompatibleType::Never);

    set_calibrate_printer("");

    return PresetsConfigSubstitutions();
}

PresetsConfigSubstitutions PresetBundle::load_user_presets(AppConfig &                                                config,
                                                           std::map<std::string, std::map<std::string, std::string>> &my_presets,
                                                           ForwardCompatibilitySubstitutionRule                       substitution_rule)
{
    // First load the vendor specific system presets.
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;
    bool process_added = false, filament_added = false, machine_added = false;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, substitution_rule %1%, preset toltal count %2%")%substitution_rule%my_presets.size();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" print's selected_idx %1%, selected_name %2%") %prints.get_selected_idx() %prints.get_selected_preset_name();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" filament's selected_idx %1%, selected_name %2%") %filaments.get_selected_idx() %filaments.get_selected_preset_name();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" printers's selected_idx %1%, selected_name %2%") %printers.get_selected_idx() %printers.get_selected_preset_name();

    // Sync removing
    remove_users_preset(config, &my_presets);

    std::map<std::string, std::map<std::string, std::string>>::iterator it;
    for (int pass = 0; pass < 2; ++pass)
    for (it = my_presets.begin(); it != my_presets.end(); it++) {
        std::string name = it->first;
        std::map<std::string, std::string>& value_map = it->second;
        // Load user root presets at first pass
        std::map<std::string, std::string>::iterator inherits_iter = value_map.find(BBL_JSON_KEY_INHERITS);
        if ((pass == 1) == (inherits_iter == value_map.end() || inherits_iter->second.empty()))
            continue;
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " start load from cloud: " << name;
        //get the type first
        std::map<std::string, std::string>::iterator type_iter = value_map.find(BBL_JSON_KEY_TYPE);
        if (type_iter == value_map.end()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(" can not find type for setting %1%")%name;
            continue;
        }
        try {
            PresetCollection *preset_collection = nullptr;
            if (type_iter->second == PRESET_IOT_PRINT_TYPE || type_iter->second == "process") {
                preset_collection = &(this->prints);
                process_added |= preset_collection->load_user_preset(name, value_map, substitutions, substitution_rule);
            }
            else if (type_iter->second == PRESET_IOT_FILAMENT_TYPE || type_iter->second == "materia") {
                preset_collection = &(this->filaments);
                filament_added |= preset_collection->load_user_preset(name, value_map, substitutions, substitution_rule);
            }
            else if (type_iter->second == PRESET_IOT_PRINTER_TYPE) {
                preset_collection = &(this->printers);
                machine_added |= preset_collection->load_user_preset(name, value_map, substitutions, substitution_rule);
            }
            else {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("invalid type %1% for setting %2%") %type_iter->second %name;
                continue;
            }
        }
        catch (const std::runtime_error& err) {
            errors_cummulative += err.what();
        }
    }
    /*if (process_added) {
        this->prints.update_after_user_presets_loaded();
    }
    if (filament_added) {
        this->filaments.update_after_user_presets_loaded();
    }
    if (machine_added) {
        this->printers.update_after_user_presets_loaded();
    }*/

    this->update_multi_material_filament_presets();
    this->update_compatible(PresetSelectCompatibleType::Never);
    //this->load_selections(config, PresetPreferences());

    set_calibrate_printer("");

    if (! errors_cummulative.empty())
    {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << errors_cummulative;
    }
        //throw Slic3r::RuntimeError(errors_cummulative);

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, process_added %1%, filament_added %2%, machine_added %3%")%process_added %filament_added %machine_added;
    return substitutions;
}

static std::string preset_entry_path(const fs::path &folder, const mz_zip_archive_file_stat &entry, int index)
{
    const std::string path(entry.m_filename);
    const auto separator = path.find_last_of("/\\");
    const std::string name = separator == std::string::npos ? path : path.substr(separator + 1);
    if (entry.m_is_directory || name == BUNDLE_STRUCTURE_JSON_NAME || !boost::iends_with(name, ".json"))
        return {};

    // ZIP names may use a legacy encoding. Preset names come from JSON, so only
    // use the archive index when creating the temporary filesystem path.
    return (folder / ("preset_" + std::to_string(index) + ".json")).make_preferred().string();
}

PresetsConfigSubstitutions PresetBundle::import_presets(std::vector<std::string> &              files,
                                                        std::function<int(std::string const &)> override_confirm,
                                                        ForwardCompatibilitySubstitutionRule    rule)
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " entry";
    PresetsConfigSubstitutions substitutions;
    int overwrite = 0;
    std::vector<std::string>   result;
    for (auto &file : files) {
        if (Slic3r::is_json_file(file)) {
            import_json_presets(substitutions, file, override_confirm, rule, overwrite, result);
        }
        // Determine if it is a preset bundle
        if (boost::iends_with(file, ".creality_printer") || boost::iends_with(file, ".creality_filament") || boost::iends_with(file, ".zip")) {
            boost::system::error_code ec;
            // create user folder
            fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
            if (!fs::exists(user_folder)) fs::create_directory(user_folder, ec);
            if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();
            // create default folder
            fs::path default_folder(user_folder / DEFAULT_USER_FOLDER_NAME);
            if (!fs::exists(default_folder)) fs::create_directory(default_folder, ec);
            if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();
            //create temp folder
            //std::string user_default_temp_dir = data_dir() + "/" + PRESET_USER_DIR + "/" + DEFAULT_USER_FOLDER_NAME + "/" + "temp";
            fs::path temp_folder(default_folder / "temp");
            std::string user_default_temp_dir = temp_folder.make_preferred().string();
            if (fs::exists(temp_folder)) fs::remove_all(temp_folder);
            fs::create_directory(temp_folder, ec);
            if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();

            file = boost::filesystem::path(file).make_preferred().string();
            mz_zip_archive zip_archive;
            mz_zip_zero_struct(&zip_archive);
            mz_bool status;

            /*if (!open_zip_reader(&zip_archive, file)) {
                BOOST_LOG_TRIVIAL(info) << "Failed to initialize reader ZIP archive";
                return substitutions;
            } else {
                BOOST_LOG_TRIVIAL(info) << "Success to initialize reader ZIP archive";
            }*/

            FILE *zipFile = boost::nowide::fopen(file.c_str(), "rb");
            status        = mz_zip_reader_init_cfile(&zip_archive, zipFile, 0, MZ_ZIP_FLAG_CASE_SENSITIVE | MZ_ZIP_FLAG_IGNORE_PATH);
            if (MZ_FALSE == status) {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Failed to initialize reader ZIP archive";
                return substitutions;
            } else {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Success to initialize reader ZIP archive";
            }

            // Extract Files
            int num_files = mz_zip_reader_get_num_files(&zip_archive);
            for (int i = 0; i < num_files; i++) {
                mz_zip_archive_file_stat file_stat;
                status = mz_zip_reader_file_stat(&zip_archive, i, &file_stat);
                if (status) {
                    std::string target_file_path = preset_entry_path(temp_folder, file_stat, i);
                    if (target_file_path.empty())
                        continue;

                    status = mz_zip_reader_extract_to_file(&zip_archive, i, target_file_path.c_str(), MZ_ZIP_FLAG_CASE_SENSITIVE);
                    // target file is opened
                    if (MZ_FALSE == status) {
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Failed to open target file: " << target_file_path;
                    } else {
                        bool is_success = import_json_presets(substitutions, target_file_path, override_confirm, rule, overwrite, result);
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " import target file: " << target_file_path << " import result" << is_success;
                    }
                }
            }
            fclose(zipFile);
            if (fs::exists(temp_folder)) fs::remove_all(temp_folder, ec);
            if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " remove directory failed: " << ec.message();
        }
    }
    files = result;
    return substitutions;
}

namespace {
std::string legacy_k3_diameter_preset(const std::string &name, const std::string &diameter);

struct K3FilamentImport {
    std::string name;
    std::string parent;
    size_t column;
};

std::vector<K3FilamentImport> k3_filament_imports(const PresetCollection &collection,
                                                  const std::string &name, const DynamicPrintConfig &config)
{
    const auto *parent = config.option<ConfigOptionString>("inherits");
    if (!parent || !boost::algorithm::ends_with(parent->value, " @Creality K3") ||
        has_nozzle_type_parameters(config) || collection.find_preset_baseline(parent->value))
        return {};

    // Standalone v7 exports omit the machine catalog. Keep its original column
    // order even when a material has no system recipe for a particular diameter.
    std::vector<K3FilamentImport> presets;
    size_t column = 0;
    for (const char *diameter : {"0.4", "0.2", "0.6", "0.8"}) {
        const size_t index = column++;
        const auto *base = collection.find_preset_baseline(legacy_k3_diameter_preset(parent->value, diameter));
        if (!base || !base->is_system || !has_nozzle_type_parameters(base->config))
            continue;
        std::string target = legacy_k3_diameter_preset(name, diameter);
        if (target == name)
            target += std::string(" @Creality K3 ") + diameter + " nozzle";
        presets.push_back({target, base->name, index});
    }
    return presets;
}

DynamicPrintConfig k3_filament_values(const DynamicPrintConfig &source, const K3FilamentImport &preset)
{
    DynamicPrintConfig values(source);
    values.opt_string("inherits") = preset.parent;
    values.option<ConfigOptionStrings>("filament_settings_id")->values = {preset.name};
    values.erase("compatible_printers"); // Use the new parent's machine compatibility.
    values.erase("filament_extruder_variant");
    values.erase("filament_nozzle_variant");
    for (const auto &key : filament_options_with_variant) {
        auto *out = dynamic_cast<ConfigOptionVectorBase *>(values.option(key));
        if (!out || out->size() <= 1)
            continue;
        // Some exports repeat the four pressure advance columns per head.
        // The first group contains the user's edited values.
        if (out->size() != 4 && !(key == "pressure_advance" && out->size() == 16))
            throw ConfigurationError("Unexpected legacy K3 filament table: " + key);
        out->resize(1);
        out->set_at(source.option(key), 0, preset.column);
    }
    return values;
}
} // namespace

bool PresetBundle::import_json_presets(PresetsConfigSubstitutions &            substitutions,
                                       std::string &                           file,
                                       std::function<int(std::string const &)> override_confirm,
                                       ForwardCompatibilitySubstitutionRule    rule,
                                       int &                                   overwrite,
                                       std::vector<std::string> &              result)
{
    try {
        DynamicPrintConfig config;
        // BBS: change to json format
        // ConfigSubstitutions config_substitutions = config.load_from_ini(preset.file, substitution_rule);
        std::map<std::string, std::string> key_values;
        std::string                        reason;
        ConfigSubstitutions                config_substitutions = config.load_from_json(file, rule, key_values, reason);
        if (!reason.empty())
            throw ConfigurationError(reason);
        std::string                        name                 = key_values[BBL_JSON_KEY_NAME];
        std::string                        version_str          = key_values[BBL_JSON_KEY_VERSION];
        boost::optional<Semver>            version              = Semver::parse(version_str);
        if (!version) return false;

        PresetCollection *collection = nullptr;
        if (config.has("printer_settings_id"))
            collection = &printers;
        else if (config.has("print_settings_id"))
            collection = &prints;
        else if (config.has("filament_settings_id")) {
            collection = &filaments;
            if (m_isCrealityFilament) {
                size_t pos = name.find("@Creality");
                if (pos == std::string::npos) {
                    std::string tmpName = name;
                    boost::replace_all(name, "@", "@Creality ");
                    std::string printerName = name.substr(name.find("@")+1, name.length());
                    key_values[BBL_JSON_KEY_NAME] = name;
                    ConfigOptionStrings* compatible_printers = config.opt<ConfigOptionStrings>("compatible_printers");
                    if (compatible_printers != nullptr) {
                        for (auto& item : compatible_printers->values) {
                            if (tmpName.find(item) != std::string::npos) {
                                item = printerName;
                            }
                        }
                    }
                    ConfigOptionStrings* filament_settings_id = config.opt<ConfigOptionStrings>("filament_settings_id");
                    if (filament_settings_id != nullptr) {
                        for (auto& item : filament_settings_id->values) {
                            item = name;
                            break;
                        }
                    }
                }
            }
        }
        if (collection == nullptr) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset type is unknown, not loading: " << name;
            return false;
        }
        if (collection->type() == Preset::TYPE_FILAMENT)
            validate_filament_constraint_cardinality(config, 1);
        auto save_one = [&](std::string name, DynamicPrintConfig config) -> bool {
            if (overwrite == 0) overwrite = 1;
            bool bHasFoundPreset = false;
            if (auto p = collection->find_preset(name, false)) {
                if (p->is_default || p->is_system) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset already present and is system preset, not loading: " << name;
                    return false;
                }
                bHasFoundPreset = true;
                if (overwrite != 2 && overwrite != 3) overwrite = override_confirm(name); //3: yes to all  2: no to all
            }
            if (overwrite == 0 || overwrite == 2) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset already present, not loading: " << name;
                return false;
            }
            if (overwrite == -1) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " cancel load, not loading: " << name;
                return false;
            }
            DynamicPrintConfig new_config;
            Preset *           inherit_preset  = nullptr;
            ConfigOption *     inherits_config = config.option(BBL_JSON_KEY_INHERITS);
            std::string        inherits_value;
            if (inherits_config) {
                ConfigOptionString *option_str = dynamic_cast<ConfigOptionString *>(inherits_config);
                inherits_value                 = option_str->value;
                inherit_preset                 = collection->find_preset(inherits_value, false, true);
                if (inherit_preset == nullptr && inherits_value.find("  @") != std::string::npos) {
                    boost::replace_all(inherits_value, "  @", " @");
                    inherit_preset = collection->find_preset(inherits_value, false, true);
                }
            }
            if (inherit_preset) {
                validate_nozzle_parameter_inheritance(inherit_preset->config, config);
                new_config = inherit_preset->config;
            } else {
                // We support custom root preset now
                /* auto inherits_config2 = dynamic_cast<ConfigOptionString*>(inherits_config);
                if (inherits_config2 && !inherits_config2->value.empty()) {
                    // we should skip this preset here
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(", can not find inherit preset for user preset %1%, just skip") % name;
                    return false;
                }*/
                // Find a default preset for the config. The PrintPresetCollection provides different default preset based on the "printer_technology" field.
                const Preset &default_preset = collection->default_preset_for(config);
                new_config                   = default_preset.config;
                if (has_nozzle_type_parameters(config)) {
                    const NozzleParameterTable table = collection->type() == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                        collection->type() == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
                    prepare_nozzle_type_parameter_defaults(new_config, table, &config);
                }
            }
            new_config.apply(std::move(config));

            if (bHasFoundPreset && overwrite == 4) {
                std::string new_name = "";
                Preset* new_preset = nullptr;
                for (int i = 1; i < 100; ++i) {
                    new_name   = name + "(" + std::to_string(i) + ")";
                    new_preset = collection->find_preset(new_name, false);
                    if (new_preset == nullptr)
                        break;
                }
                if (!new_preset) {
                    name = new_name;
                    if (collection == &filaments)
                        new_config.option<ConfigOptionStrings>("filament_settings_id", true)->values = {name};
                }
            }

            bool detach = false;
            if (inherit_preset == nullptr) {
                if (config.has(BBL_JSON_KEY_INHERITS)) {
                    const ConfigOption* opt = config.option(BBL_JSON_KEY_INHERITS);
                    if (opt != nullptr) {
                        std::string value = opt->serialize();
                        if (value.empty())
                            detach = true;
                    }
                }
            }

            Preset &preset     = collection->load_preset(collection->path_from_name(name, detach), name, std::move(new_config), false);
            if (key_values.find(BBL_JSON_KEY_FILAMENT_ID) != key_values.end())
                preset.filament_id = key_values[BBL_JSON_KEY_FILAMENT_ID];
            preset.is_external = true;
            preset.version     = *version;
            inherit_preset     = collection->find_preset(inherits_value, false, true); // pointer maybe wrong after insert, redo find
            if (inherit_preset) preset.base_id = inherit_preset->setting_id;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << preset.name << " have filament_id: " << preset.filament_id << " and base_id: " << preset.base_id;
            Preset::normalize(preset.config);
            // Report configuration fields, which are misplaced into a wrong group.
            const Preset &default_preset = collection->default_preset_for(new_config);
            std::string   incorrect_keys = Preset::remove_invalid_keys(preset.config, default_preset.config);
            if (!incorrect_keys.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a preset file: The preset \"" << preset.file
                                         << "\" contains the following incorrect keys: " << incorrect_keys << ", which were removed";
            }
            if (!config_substitutions.empty())
                substitutions.push_back({name, collection->type(), PresetConfigSubstitutions::Source::UserFile, file, std::move(config_substitutions)});

            preset.save(inherit_preset ? &inherit_preset->config : nullptr);
            return true;
        };

        auto variants = collection == &filaments ? k3_filament_imports(*collection, name, config)
                                                : std::vector<K3FilamentImport>{};
        if (variants.empty()) {
            if (!save_one(name, std::move(config)))
                return false;
        } else {
            bool saved = false;
            for (const auto &variant : variants) {
                saved |= save_one(variant.name, k3_filament_values(config, variant));
                if (overwrite == -1)
                    break;
            }
            if (!saved)
                return false;
        }
        result.push_back(file);
    } catch (const std::ifstream::failure &err) {
        ++m_errors;
        BOOST_LOG_TRIVIAL(error) << boost::format("The config cannot be loaded: %1%. Reason: %2%") % file % err.what();
    } catch (const std::runtime_error &err) {
        ++m_errors;
        BOOST_LOG_TRIVIAL(error) << boost::format("Failed importing config file: %1%. Reason: %2%") % file % err.what();
    }
    return true;
}



int PresetBundle::getJsonFileInfo(const std::string& file, STGetJsonFileInfo& stGetJsonFileInfo)
{
    int nRet = 0;
    try {
        DynamicPrintConfig config;
        // BBS: change to json format
        // ConfigSubstitutions config_substitutions = config.load_from_ini(preset.file, substitution_rule);
        std::map<std::string, std::string> key_values;
        std::string                        reason;
        ConfigSubstitutions config_substitutions = config.load_from_json(file, ForwardCompatibilitySubstitutionRule::Enable, key_values,
                                                                         reason);
        std::string                        name                 = key_values[BBL_JSON_KEY_NAME];
        std::string                        version_str          = key_values[BBL_JSON_KEY_VERSION];
        boost::optional<Semver>            version              = Semver::parse(version_str);
        if (!version)
            return -1;

        PresetCollection* collection = nullptr;
        if (config.has("printer_settings_id")) {
            collection = &printers;
            stGetJsonFileInfo.type = 1;
        } else if (config.has("print_settings_id")) {
            collection = &prints;
            stGetJsonFileInfo.type = 3;
        } else if (config.has("filament_settings_id")) {
            collection = &filaments;
            stGetJsonFileInfo.type = 2;
            if (m_isCrealityFilament) {
                size_t pos = name.find("@Creality");
                if (pos == std::string::npos) {
                    boost::replace_all(name, "@", "@Creality ");
                }
            }
        }
        stGetJsonFileInfo.name = name;
        if (collection == nullptr) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset type is unknown, not loading: " << name;
            return -1;
        }

        if (collection == &filaments) {
            const auto variants = k3_filament_imports(*collection, name, config);
            for (const auto &variant : variants) {
                if (collection->find_preset(variant.name, false)) {
                    stGetJsonFileInfo.hasSamePreset = true;
                    stGetJsonFileInfo.name = variant.name;
                    return 1;
                }
            }
            if (!variants.empty())
                return 0;
        }
        if (auto p = collection->find_preset(name, false)) {
            if (p->is_default || p->is_system) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset already present and is system preset, not loading: " << name;
                return -2;
            }
            stGetJsonFileInfo.hasSamePreset = true;
            nRet                            = 1;
        }
    } catch (const std::ifstream::failure& err) {

        BOOST_LOG_TRIVIAL(error) << boost::format("The config cannot be loaded: %1%. Reason: %2%") % file % err.what();
        return -1;
    } catch (const std::runtime_error& err) {

        BOOST_LOG_TRIVIAL(error) << boost::format("Failed importing config file: %1%. Reason: %2%") % file % err.what();
        return -1;
    }
    return nRet;
}

PresetsConfigSubstitutions PresetBundle::import_presets_multifile(std::vector<std::string>&                                files,
    std::function<int(const std::list<STOverrideConfirmFile*>&)> override_confirm,
                                          ForwardCompatibilitySubstitutionRule                     rule)
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " entry";
    PresetsConfigSubstitutions substitutions;
    int                        overwrite = 0;
    std::vector<std::string>   result;

    std::list<STOverrideConfirmFile*> lstOverrideConfirmFile;
    for (auto& file : files) {
        for (auto item : lstOverrideConfirmFile) {
            delete item;
        }
        lstOverrideConfirmFile.clear();
        m_isCrealityPrinter  = false;
        m_isCrealityFilament = false;

        STOverrideConfirmFile* pSTOverrideConfirmFile = new STOverrideConfirmFile;
        lstOverrideConfirmFile.push_back(pSTOverrideConfirmFile);
        boost::filesystem::path path     = boost::filesystem::path(file);
        pSTOverrideConfirmFile->fileName = path.filename().string();
        if (Slic3r::is_json_file(file)) {
            STGetJsonFileInfo stJsonFileInfo;
            int              n = getJsonFileInfo(file, stJsonFileInfo);
            if (n < 0) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " getJsonFileInfo failed.ret=" << n;
                continue;
                //return substitutions;
            }
            if (stJsonFileInfo.type == 1) {
                pSTOverrideConfirmFile->lstPrinterPreset.push_back(stJsonFileInfo.name);
            } else if (stJsonFileInfo.type == 2) {
                pSTOverrideConfirmFile->lstFilamentPreset.push_back(stJsonFileInfo.name);
            } else if (stJsonFileInfo.type == 3) {
                pSTOverrideConfirmFile->lstProcessPreset.push_back(stJsonFileInfo.name);
            } else {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " getJsonFileInfo failed.type=" << stJsonFileInfo.type;
                continue;
                //return substitutions;
            }
            import_json_presets(substitutions, file, [&](std::string const& name) { 
                return override_confirm(lstOverrideConfirmFile);
                }, rule, overwrite, result);
        }
        // Determine if it is a preset bundle
        if (boost::iends_with(file, ".creality_printer") || boost::iends_with(file, ".creality_filament") ||
            boost::iends_with(file, ".zip")) {
            if (boost::iends_with(file, ".creality_printer"))
                m_isCrealityPrinter = true;
            if (boost::iends_with(file, ".creality_filament"))
                m_isCrealityFilament = true;

            boost::system::error_code ec;
            // create user folder
            fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
            if (!fs::exists(user_folder))
                fs::create_directory(user_folder, ec);
            if (ec)
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();
            // create default folder
            fs::path default_folder(user_folder / DEFAULT_USER_FOLDER_NAME);
            if (!fs::exists(default_folder))
                fs::create_directory(default_folder, ec);
            if (ec)
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();
            // create temp folder
            // std::string user_default_temp_dir = data_dir() + "/" + PRESET_USER_DIR + "/" + DEFAULT_USER_FOLDER_NAME + "/" + "temp";
            fs::path    temp_folder(default_folder / "temp");
            std::string user_default_temp_dir = temp_folder.make_preferred().string();
            if (fs::exists(temp_folder))
                fs::remove_all(temp_folder);
            fs::create_directory(temp_folder, ec);
            if (ec)
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();

            file = boost::filesystem::path(file).make_preferred().string();

            int override    = 0;
            int refOverride = override;
            {
                mz_zip_archive zip_archive;
                mz_zip_zero_struct(&zip_archive);
                mz_bool status;

                /*if (!open_zip_reader(&zip_archive, file)) {
                    BOOST_LOG_TRIVIAL(info) << "Failed to initialize reader ZIP archive";
                    return substitutions;
                } else {
                    BOOST_LOG_TRIVIAL(info) << "Success to initialize reader ZIP archive";
                }*/

                FILE* zipFile = boost::nowide::fopen(file.c_str(), "rb");
                status        = mz_zip_reader_init_cfile(&zip_archive, zipFile, 0, MZ_ZIP_FLAG_CASE_SENSITIVE | MZ_ZIP_FLAG_IGNORE_PATH);
                if (MZ_FALSE == status) {
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Failed to initialize reader ZIP archive";
                    return substitutions;
                } else {
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Success to initialize reader ZIP archive";
                }

                // Extract Files
                int num_files = mz_zip_reader_get_num_files(&zip_archive);

                bool hasSamePreset = false;
                for (int i = 0; i < num_files; i++) {
                    mz_zip_archive_file_stat file_stat;
                    status = mz_zip_reader_file_stat(&zip_archive, i, &file_stat);
                    if (status) {
                        std::string target_file_path = preset_entry_path(temp_folder, file_stat, i);
                        if (target_file_path.empty())
                            continue;

                        status = mz_zip_reader_extract_to_file(&zip_archive, i, target_file_path.c_str(),
                                                               MZ_ZIP_FLAG_CASE_SENSITIVE);
                        // target file is opened
                        if (MZ_FALSE == status) {
                            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Failed to open target file: " << target_file_path;
                        } else {
                            STGetJsonFileInfo stJsonFileInfo;
                            int nRet = getJsonFileInfo(target_file_path, stJsonFileInfo);
                            if (nRet == -2) {
                                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " Failed to getJsonFileInfo ret=" << nRet << ",file=" << target_file_path;
                                continue;
                            } else if (nRet != 0 && nRet != 1) {
                                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " Failed to getJsonFileInfo ret=" << nRet << ",file=" << target_file_path;
                                continue;
                            }
                                //return substitutions;
                            if (stJsonFileInfo.hasSamePreset) {
                                hasSamePreset = true;
                                if (stJsonFileInfo.type == 1) {
                                    pSTOverrideConfirmFile->lstPrinterPreset.push_back(stJsonFileInfo.name);
                                } else if (stJsonFileInfo.type == 2) {
                                    pSTOverrideConfirmFile->lstFilamentPreset.push_back(stJsonFileInfo.name);
                                } else if (stJsonFileInfo.type == 3) {
                                    pSTOverrideConfirmFile->lstProcessPreset.push_back(stJsonFileInfo.name);
                                } else {
                                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " Failed to getJsonFileInfo ret=" << nRet << ",type=" << stJsonFileInfo.type <<",file=" << target_file_path;
                                    continue;
                                    //return substitutions;
                                }
                            }
                        }
                    }
                }
                fclose(zipFile);

                if (hasSamePreset) {
                    override = override_confirm(lstOverrideConfirmFile);
                    if (override == -1) {
                        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " cancel load, not loading: " << file;
                        continue;
                    }
                }
            }

            mz_zip_archive zip_archive;
            mz_zip_zero_struct(&zip_archive);
            mz_bool status;

            /*if (!open_zip_reader(&zip_archive, file)) {
                BOOST_LOG_TRIVIAL(info) << "Failed to initialize reader ZIP archive";
                return substitutions;
            } else {
                BOOST_LOG_TRIVIAL(info) << "Success to initialize reader ZIP archive";
            }*/

            FILE* zipFile = boost::nowide::fopen(file.c_str(), "rb");
            status        = mz_zip_reader_init_cfile(&zip_archive, zipFile, 0, MZ_ZIP_FLAG_CASE_SENSITIVE | MZ_ZIP_FLAG_IGNORE_PATH);
            if (MZ_FALSE == status) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " Failed to initialize reader ZIP archive,file=" << file;
                continue;
                //return substitutions;
            } else {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Success to initialize reader ZIP archive";
            }

            // Extract Files
            int num_files = mz_zip_reader_get_num_files(&zip_archive);
            for (int i = 0; i < num_files; i++) {
                mz_zip_archive_file_stat file_stat;
                status = mz_zip_reader_file_stat(&zip_archive, i, &file_stat);
                if (status) {
                    std::string target_file_path = preset_entry_path(temp_folder, file_stat, i);
                    if (target_file_path.empty())
                        continue;

                    status = mz_zip_reader_extract_to_file(&zip_archive, i, target_file_path.c_str(),
                                                           MZ_ZIP_FLAG_CASE_SENSITIVE);
                    // target file is opened
                    if (MZ_FALSE == status) {
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Failed to open target file: " << target_file_path;
                    } else {
                        bool is_success = import_json_presets(
                            substitutions, target_file_path, [&](std::string const& name) { return override; }, rule, refOverride,
                                                                        result);
                        BOOST_LOG_TRIVIAL(info)
                            << __FUNCTION__ << " import target file: " << target_file_path << " import result" << is_success;
                    }
                }
            }
            fclose(zipFile);
            if (fs::exists(temp_folder))
                fs::remove_all(temp_folder, ec);
            if (ec)
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " remove directory failed: " << ec.message();
        }
    }
    files = result;
    for (auto item : lstOverrideConfirmFile) {
        delete item;
    }
    lstOverrideConfirmFile.clear();
    return substitutions;
}

//BBS save user preset to user_id preset folder
void PresetBundle::save_user_presets(AppConfig& config, std::vector<std::string>& need_to_delete_list)
{
    std::string user_sub_folder = DEFAULT_USER_FOLDER_NAME;
    if (!config.get("preset_folder").empty())
        user_sub_folder = config.get("preset_folder");
    //BBS: change directory by design
    const std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/"+ user_sub_folder;

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, save to %1%")%dir_user_presets;

    fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
    if (!fs::exists(user_folder))
        fs::create_directory(user_folder);

    fs::path folder(dir_user_presets);
    if (!fs::exists(folder))
        fs::create_directory(folder);

    this->prints.save_user_presets(dir_user_presets, PRESET_PRINT_NAME, need_to_delete_list);
    this->filaments.save_user_presets(dir_user_presets, PRESET_FILAMENT_NAME, need_to_delete_list);
    this->printers.save_user_presets(dir_user_presets, PRESET_PRINTER_NAME, need_to_delete_list);
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished");
}

//BBS: save user preset to user_id preset folder
void PresetBundle::update_user_presets_directory(const std::string preset_folder)
{
    //BBS: change directory by design
    const std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/"+ preset_folder;

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, update directory to %1%")%dir_user_presets;

    fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
    if (!fs::exists(user_folder))
        fs::create_directory(user_folder);

    fs::path folder(dir_user_presets);
    if (!fs::exists(folder))
        fs::create_directory(folder);

    this->prints.update_user_presets_directory(dir_user_presets, PRESET_PRINT_NAME);
    this->filaments.update_user_presets_directory(dir_user_presets, PRESET_FILAMENT_NAME);
    this->printers.update_user_presets_directory(dir_user_presets, PRESET_PRINTER_NAME);
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished");
}

void PresetBundle::remove_user_presets_directory(const std::string preset_folder)
{
    const std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/" + preset_folder;

    if (preset_folder.empty()) {
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": preset_folder is empty, no need to remove directory : %1%") % dir_user_presets;
        return;
    }
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, delete directory : %1%") % dir_user_presets;
    fs::path folder(dir_user_presets);
    if (fs::exists(folder)) {
        fs::remove_all(folder);
    }
}

void PresetBundle::update_system_preset_setting_ids(std::map<std::string, std::map<std::string, std::string>>& system_presets)
{
    for (auto iterator: system_presets)
    {
        std::string name = iterator.first;
        std::map<std::string, std::string>& value_map = iterator.second;
        //get the type first
        std::map<std::string, std::string>::iterator type_iter = value_map.find(BBL_JSON_KEY_TYPE);
        if (type_iter == value_map.end()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(" can not find type for setting %1%")%name;
            continue;
        }
        PresetCollection *preset_collection = nullptr;
        if (type_iter->second == PRESET_IOT_PRINTER_TYPE) {
            preset_collection = &(this->printers);
        }
        else if (type_iter->second == PRESET_IOT_PRINTER_TYPE) {
            preset_collection = &(this->printers);
        }
        else if (type_iter->second == PRESET_IOT_PRINTER_TYPE) {
            preset_collection = &(this->printers);
        }
        else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("invalid type %1% for setting %2%") %type_iter->second %name;
            continue;
        }
        std::string setting_id;
        if (value_map.count(BBL_JSON_KEY_SETTING_ID) > 0)
            setting_id = value_map[BBL_JSON_KEY_SETTING_ID];
        else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(" can not find setting_id for setting %1%")%name;
            continue;
        }
        Preset* preset = preset_collection->find_preset(name, false, true);
        if (preset) {
            if (!preset->setting_id.empty() && (preset->setting_id.compare(setting_id) != 0)) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << boost::format("name %1%, local setting_id %2% is different with remote id %3%")
                    %preset->name %preset->setting_id %setting_id;
            }
            else if (preset->setting_id.empty())
                preset->setting_id = setting_id;
        }
        else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("can not find setting %1% in system presets, type %2%") %name %type_iter->second;
            continue;
        }
    }
    return;
}

//BBS: validate printers from previous project
static std::set<std::string> gcodes_key_set =  {"filament_end_gcode", "filament_start_gcode", "change_filament_gcode", "layer_change_gcode", "machine_end_gcode", "machine_pause_gcode", "machine_start_gcode",
            "template_custom_gcode", "printing_by_object_gcode", "before_layer_change_gcode", "time_lapse_gcode", "time_flush_gcode"};
int PresetBundle::validate_presets(const std::string &file_name, DynamicPrintConfig& config, std::set<std::string>& different_gcodes)
{
    bool    validated = false;
    std::vector<std::string> inherits_values                        = config.option<ConfigOptionStrings>("inherits_group", true)->values;
    std::vector<std::string> filament_preset_name                   = config.option<ConfigOptionStrings>("filament_settings_id", true)->values;
    std::string printer_preset                                      = config.option<ConfigOptionString>("printer_settings_id", true)->value;
    bool has_different_settings_to_system                           = config.option("different_settings_to_system")?true:false;
    std::vector<std::string> different_values;
    int     ret = VALIDATE_PRESETS_SUCCESS;

    if (has_different_settings_to_system)
        different_values = config.option<ConfigOptionStrings>("different_settings_to_system", true)->values;

    //PrinterTechnology printer_technology = Preset::printer_technology(config);
    // A multi-extruder project may contain one filament parameter value per
    // physical extruder/nozzle selection while still referencing fewer actual
    // filament presets.  Using filament_diameter here creates empty preset
    // names and reports them as customized presets (shown as a lone "-").
    // The settings-id vector is the authoritative list of presets stored in
    // the project. Keep the diameter count only as a legacy fallback.
    size_t filament_count = filament_preset_name.size();
    while (filament_count > 0 && filament_preset_name[filament_count - 1].empty())
        --filament_count;
    if (filament_count == 0) {
        if (const auto *diameters = config.option<ConfigOptionFloats>("filament_diameter"))
            filament_count = diameters->size();
    }
    inherits_values.resize(filament_count + 2, std::string());
    different_values.resize(filament_count + 2, std::string());
    filament_preset_name.resize(filament_count, std::string());

    std::string printer_inherits = inherits_values[filament_count + 1];

    validated = this->printers.validate_preset(printer_preset, printer_inherits);
    if (!validated) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found the printer preset not inherit from system") % file_name;
        different_gcodes.emplace(printer_preset);
        ret = VALIDATE_PRESETS_PRINTER_NOT_FOUND;
    }
    for(unsigned int index = 0; index < filament_count; index ++)
    {
        std::string filament_preset = filament_preset_name[index];
        std::string filament_inherits = inherits_values[index+1];

        validated = this->filaments.validate_preset(filament_preset, filament_inherits);
        if (!validated) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found the filament %2% preset not inherit from system") % file_name %(index+1);
            different_gcodes.emplace(filament_preset);
            ret = VALIDATE_PRESETS_FILAMENTS_NOT_FOUND;
        }
    }

    //self defined presets, return directly
    if (ret)
    {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found self defined presets, count %2%") %file_name %different_gcodes.size();
        return ret;
    }

    for(unsigned int index = 1; index < filament_count; index ++)
    {
        std::string different_settingss = different_values[index];

        std::vector<std::string> different_keys;

        Slic3r::unescape_strings_cstyle(different_settingss, different_keys);

        for (unsigned int j = 0; j < different_keys.size(); j++) {
            if (gcodes_key_set.find(different_keys[j]) != gcodes_key_set.end()) {
                different_gcodes.emplace(different_keys[j]);
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":preset index %1%, different key %2%") %index %different_keys[j];
            }
        }
    }

    if (!different_gcodes.empty())
    {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found different gcodes count %2%") %file_name %different_gcodes.size();
        return VALIDATE_PRESETS_MODIFIED_GCODES;
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":file_name %1%, validate presets success!") % file_name;

    return VALIDATE_PRESETS_SUCCESS;
}

void PresetBundle::remove_users_preset(AppConfig &config, std::map<std::string, std::map<std::string, std::string>> *my_presets)
{
    auto check_removed = [my_presets, this](Preset &preset) -> bool {
        if (my_presets == nullptr) return true;
        if (my_presets->find(preset.name) != my_presets->end()) return false;
        if (!preset.sync_info.empty()) return false; // syncing, not remove
        if (preset.setting_id.empty()) return false; // no id, not remove
        // Saved preset is removed by another session
        if (preset.is_dirty) {
            preset.setting_id.clear();
            return false;
        }
        preset.remove_files();
        return true;
    };
    std::string preset_folder_user_id = config.get("preset_folder");
    std::string printer_selected_preset_name = printers.get_selected_preset().name;
    bool need_reset_printer_preset = false;
    for (auto it = printers.begin(); it != printers.end();) {
        if (it->is_user() /*&& it->user_id.compare(preset_folder_user_id) == 0*/ && check_removed(*it)) {
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":printers erase %1%, type %2%， user_id %3%") % it->name % Preset::get_type_string(it->type) % it->user_id;
            if (it->name == printer_selected_preset_name)
                need_reset_printer_preset = true;
            it = printers.erase(it);
        }
        else {
            it++;
        }
    }

    if (need_reset_printer_preset) {
        std::string default_printer_model = BBL_DEFAULT_PRINTER_MODEL;
        std::string default_printer_name;
        for (auto it = printers.begin(); it != printers.end(); it++) {
            if (it->config.has("printer_model")) {
                if (it->config.opt_string("printer_model") == default_printer_model) {
                    default_printer_name = it->name;
                    break;
                }
            }
        }
        printers.select_preset_by_name(default_printer_name, true);
    } else {
        printers.select_preset_by_name(printer_selected_preset_name, false);
    }

    std::string selected_print_name = prints.get_selected_preset().name;
    bool need_reset_print_preset = false;
    // remove preset if user_id is not current user
    for (auto it = prints.begin(); it != prints.end();) {
        if (it->is_user() && it->user_id.compare(preset_folder_user_id) == 0 && check_removed(*it)) {
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":prints erase %1%, type %2%， user_id %3%")%it->name %Preset::get_type_string(it->type) %it->user_id;
            if (it->name == selected_print_name)
                need_reset_print_preset = true;
            it = prints.erase(it);
        }
        else {
            it++;
        }
    }
    if (need_reset_print_preset && printers.get_selected_preset().config.has("default_print_profile")) {
        std::string default_print_profile_name = printers.get_selected_preset().config.opt_string("default_print_profile");
        prints.select_preset_by_name(default_print_profile_name, true);
    } else {
        prints.select_preset_by_name(selected_print_name, false);
    }

    std::string selected_filament_name = filaments.get_selected_preset().name;
    bool need_reset_filament_preset = false;
    for (auto it = filaments.begin(); it != filaments.end();) {
        if (it->is_user() && it->user_id.compare(preset_folder_user_id) == 0 && check_removed(*it)) {
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":filaments erase %1%, type %2%， user_id %3%")%it->name %Preset::get_type_string(it->type) %it->user_id;
            if (it->name == selected_filament_name)
                need_reset_filament_preset = true;
            it = filaments.erase(it);
        }
        else {
            it++;
        }
    }
    if (need_reset_filament_preset && printers.get_selected_preset().config.has("default_filament_profile")) {
        const std::vector<std::string>& prefered_filament_profiles = printers.get_selected_preset().config.option<ConfigOptionStrings>("default_filament_profile")->values;
        if (prefered_filament_profiles.size() > 0)
            filaments.select_preset_by_name(prefered_filament_profiles[0], true);
    } else {
        filaments.select_preset_by_name(selected_filament_name, false);
    }

    update_compatible(PresetSelectCompatibleType::Always);

    /* set selected preset */
    for (size_t i = 0; i < filament_presets.size(); ++i)
    {
        auto preset = this->filaments.find_preset(filament_presets[i]);
        if (preset == nullptr)
            filament_presets[i] = filaments.get_selected_preset_name();
    }
}

// Load system presets into this PresetBundle.
// For each vendor, there will be a single PresetBundle loaded.
/*std::pair<PresetsConfigSubstitutions, std::string> PresetBundle::load_system_presets(ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, compatibility_rule %1%")%compatibility_rule;
    if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSystemSilent)
        // Loading system presets, don't log substitutions.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::EnableSilent;
    else if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem)
        // Loading system presets, throw on unknown option value.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::Disable;

    // Here the vendor specific read only Config Bundles are stored.
    //BBS: change directory by design
    boost::filesystem::path     dir = (boost::filesystem::path(data_dir()) / PRESET_SYSTEM_DIR).make_preferred();
    PresetsConfigSubstitutions  substitutions;
    std::string                 errors_cummulative;
    bool                        first = true;
    for (auto &dir_entry : boost::filesystem::directory_iterator(dir))
        if (Slic3r::is_ini_file(dir_entry)) {
            std::string name = dir_entry.path().filename().string();
            // Remove the .ini suffix.
            name.erase(name.size() - 4);
            try {
                // Load the config bundle, flatten it.
                if (first) {
                    // Reset this PresetBundle and load the first vendor config.
                    append(substitutions, this->load_configbundle(dir_entry.path().string(), PresetBundle::LoadSystem, compatibility_rule).first);
                    first = false;
                } else {
                    // Load the other vendor configs, merge them with this PresetBundle.
                    // Report duplicate profiles.
                    PresetBundle other;
                    append(substitutions, other.load_configbundle(dir_entry.path().string(), PresetBundle::LoadSystem, compatibility_rule).first);
                    std::vector<std::string> duplicates = this->merge_presets(std::move(other));
                    if (! duplicates.empty()) {
                        errors_cummulative += "Vendor configuration file " + name + " contains the following presets with names used by other vendors: ";
                        for (size_t i = 0; i < duplicates.size(); ++ i) {
                            if (i > 0)
                                errors_cummulative += ", ";
                            errors_cummulative += duplicates[i];
                        }
                    }
                }
            } catch (const std::runtime_error &err) {
                errors_cummulative += err.what();
                errors_cummulative += "\n";
            }
        }
    if (first) {
		// No config bundle loaded, reset.
		this->reset(false);
	}

	this->update_system_maps();
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, errors_cummulative %1%")%errors_cummulative;
    return std::make_pair(std::move(substitutions), errors_cummulative);
}*/

//BBS: add json related logic, load system presets from json
std::pair<PresetsConfigSubstitutions, std::string> PresetBundle::load_system_presets_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, compatibility_rule %1%")%compatibility_rule;
    if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSystemSilent)
        // Loading system presets, don't log substitutions.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::EnableSilent;
    else if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem)
        // Loading system presets, throw on unknown option value.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::Disable;

    // Here the vendor specific read only Config Bundles are stored.
    //BBS: change directory by design
    boost::filesystem::path     dir = (boost::filesystem::path(data_dir()) / PRESET_SYSTEM_DIR).make_preferred();
    if (validation_mode)
        dir = (boost::filesystem::path(data_dir())).make_preferred();

    PresetsConfigSubstitutions  substitutions;
    std::string                 errors_cummulative;
    bool                        first = true;
    for (auto &dir_entry : boost::filesystem::directory_iterator(dir))
    {
        std::string vendor_file = dir_entry.path().string();
        if (Slic3r::is_json_file(vendor_file)) {
            std::string vendor_name = dir_entry.path().filename().string();
            // Remove the .json suffix.
            vendor_name.erase(vendor_name.size() - 5);

            if (validation_mode && !vendor_to_validate.empty() && vendor_name != vendor_to_validate)
                continue;

            try {
                // Load the config bundle, flatten it.
                if (first) {
                    // Reset this PresetBundle and load the first vendor config.
                    append(substitutions, this->load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadSystem, compatibility_rule).first);
                    first = false;
                } else {
                    // Load the other vendor configs, merge them with this PresetBundle.
                    // Report duplicate profiles.
                    PresetBundle other;
                    append(substitutions, other.load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadSystem, compatibility_rule).first);
                    std::vector<std::string> duplicates = this->merge_presets(std::move(other));
                    if (! duplicates.empty()) {
                        errors_cummulative += "Found duplicated settings in vendor " + vendor_name + "'s json file lists: ";
                        for (size_t i = 0; i < duplicates.size(); ++ i) {
                            if (i > 0)
                                errors_cummulative += ", ";
                            errors_cummulative += duplicates[i];
                        }
                    }
                }
            } catch(ConfigurationError &err){
                throw err;
            }catch (const std::runtime_error &err) {
                if (validation_mode)
                    throw err;
                else {
                    errors_cummulative += err.what();
                    errors_cummulative += "\n";
                }
            }
        }
    }

    if (first) {
		// No config bundle loaded, reset.
		this->reset(false);
	}

	this->update_system_maps();
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, errors_cummulative %1%")%errors_cummulative;
    return std::make_pair(std::move(substitutions), errors_cummulative);
}

std::pair<PresetsConfigSubstitutions, std::string> PresetBundle::load_system_models_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, compatibility_rule %1%") % compatibility_rule;
    if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSystemSilent)
        // Loading system presets, don't log substitutions.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::EnableSilent;
    else if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem)
        // Loading system presets, throw on unknown option value.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::Disable;

    // Here the vendor specific read only Config Bundles are stored.
    boost::filesystem::path    dir = (boost::filesystem::path(resources_dir()) / "profiles").make_preferred();
    PresetsConfigSubstitutions substitutions;
    std::string                errors_cummulative;
    for (auto &dir_entry : boost::filesystem::directory_iterator(dir)) {
        std::string vendor_file = dir_entry.path().string();
        if (Slic3r::is_json_file(vendor_file)) {
            std::string vendor_name = dir_entry.path().filename().string();
            // Remove the .json suffix.
            vendor_name.erase(vendor_name.size() - 5);
            try {
                // Load the config bundle, flatten it.
                append(substitutions, load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadVendorOnly, compatibility_rule).first);
            } catch (const std::runtime_error &err) {
                errors_cummulative += err.what();
                errors_cummulative += "\n";
            }
        }
    }

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, errors_cummulative %1%") % errors_cummulative;
    return std::make_pair(std::move(substitutions), errors_cummulative);
}

std::pair<PresetsConfigSubstitutions, std::string> PresetBundle::load_system_filaments_json(ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, compatibility_rule %1%") % compatibility_rule;
    if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSystemSilent)
        // Loading system presets, don't log substitutions.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::EnableSilent;
    else if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem)
        // Loading system presets, throw on unknown option value.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::Disable;

    // Here the vendor specific read only Config Bundles are stored.
    boost::filesystem::path    dir = (boost::filesystem::path(resources_dir()) / "profiles").make_preferred();
    PresetsConfigSubstitutions substitutions;
    std::string                errors_cummulative;
    bool                       first = true;
    for (auto &dir_entry : boost::filesystem::directory_iterator(dir)) {
        std::string vendor_file = dir_entry.path().string();
        if (Slic3r::is_json_file(vendor_file)) {
            std::string vendor_name = dir_entry.path().filename().string();
            // Remove the .json suffix.
            vendor_name.erase(vendor_name.size() - 5);
            try {
                if (first) {
                    // Reset this PresetBundle and load the first vendor config.
                    append(substitutions, this->load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadSystem | PresetBundle::LoadFilamentOnly, compatibility_rule).first);
                    first = false;
                } else {
                    // Load the other vendor configs, merge them with this PresetBundle.
                    // Report duplicate profiles.
                    PresetBundle other;
                    append(substitutions, other.load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadSystem | PresetBundle::LoadFilamentOnly, compatibility_rule).first);
                    std::vector<std::string> duplicates = this->merge_presets(std::move(other));
                    if (!duplicates.empty()) {
                        errors_cummulative += "Found duplicated settings in vendor " + vendor_name + "'s json file lists: ";
                        for (size_t i = 0; i < duplicates.size(); ++i) {
                            if (i > 0) errors_cummulative += ", ";
                            errors_cummulative += duplicates[i];
                        }
                    }
                }
            } catch (const std::runtime_error &err) {
                errors_cummulative += err.what();
                errors_cummulative += "\n";
            }
        }
    }

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, errors_cummulative %1%") % errors_cummulative;
    return std::make_pair(std::move(substitutions), errors_cummulative);
}

VendorProfile PresetBundle::get_custom_vendor_models() const
{
    VendorProfile vendor;
    vendor.name = PRESET_CUSTOM_VENDOR;
    vendor.id   = PRESET_CUSTOM_VENDOR;
    for (auto &preset : printers.get_presets()) {
        if (preset.is_system) continue;
        if (printers.get_preset_base(preset) != &preset) continue;
        if (preset.is_default) continue;
        auto model = preset.config.opt_string("printer_model");
        auto variant = preset.config.opt_string("printer_variant");
        auto iter_model = std::find_if(vendor.models.begin(), vendor.models.end(), [model](VendorProfile::PrinterModel &m) {
            return m.name == model;
        });
        if (iter_model == vendor.models.end()) {
            iter_model = vendor.models.emplace(vendor.models.end(), VendorProfile::PrinterModel{});
            iter_model->id       = model;
            iter_model->name     = model;
            iter_model->variants = {VendorProfile::PrinterVariant(variant)};
        } else {
            iter_model->variants.push_back(VendorProfile::PrinterVariant(variant));
        }
    }
    return vendor;
}

// Merge one vendor's presets with the other vendor's presets, report duplicates.
std::vector<std::string> PresetBundle::merge_presets(PresetBundle &&other)
{
    this->vendors.insert(other.vendors.begin(), other.vendors.end());
    std::vector<std::string> duplicate_prints        = this->prints       .merge_presets(std::move(other.prints),        this->vendors);
    std::vector<std::string> duplicate_sla_prints    = this->sla_prints   .merge_presets(std::move(other.sla_prints),    this->vendors);
    std::vector<std::string> duplicate_filaments     = this->filaments    .merge_presets(std::move(other.filaments),     this->vendors);
    std::vector<std::string> duplicate_sla_materials = this->sla_materials.merge_presets(std::move(other.sla_materials), this->vendors);
    std::vector<std::string> duplicate_printers      = this->printers     .merge_presets(std::move(other.printers),      this->vendors);
	append(this->obsolete_presets.prints,        std::move(other.obsolete_presets.prints));
	append(this->obsolete_presets.sla_prints,    std::move(other.obsolete_presets.sla_prints));
	append(this->obsolete_presets.filaments,     std::move(other.obsolete_presets.filaments));
    append(this->obsolete_presets.sla_materials, std::move(other.obsolete_presets.sla_materials));
	append(this->obsolete_presets.printers,      std::move(other.obsolete_presets.printers));
	append(duplicate_prints, std::move(duplicate_sla_prints));
	append(duplicate_prints, std::move(duplicate_filaments));
    append(duplicate_prints, std::move(duplicate_sla_materials));
    append(duplicate_prints, std::move(duplicate_printers));
    m_errors += other.m_errors;
    return duplicate_prints;
}

void PresetBundle::update_system_maps()
{
    this->prints 	   .update_map_system_profile_renamed();
    this->sla_prints   .update_map_system_profile_renamed();
    this->filaments    .update_map_system_profile_renamed();
    this->sla_materials.update_map_system_profile_renamed();
    this->printers     .update_map_system_profile_renamed();

    this->prints       .update_map_alias_to_profile_name();
    this->sla_prints   .update_map_alias_to_profile_name();
    this->filaments    .update_map_alias_to_profile_name();
    this->sla_materials.update_map_alias_to_profile_name();
}

static inline std::string remove_ini_suffix(const std::string &name)
{
    std::string out = name;
    if (boost::iends_with(out, ".ini"))
        out.erase(out.end() - 4, out.end());
    return out;
}

// Set the "enabled" flag for printer vendors, printer models and printer variants
// based on the user configuration.
// If the "vendor" section is missing, enable all models and variants of the particular vendor.
void PresetBundle::load_installed_printers(const AppConfig &config)
{
	this->update_system_maps();
    for (auto &preset : printers)
    {
        preset.set_visible_from_appconfig(config);
    }
}

void PresetBundle::load_user_printer_state(const AppConfig &config)
{
    for (auto &preset : printers)
    {
        preset.set_user_presets_from_appconfig(config);
    }
}

const std::string& PresetBundle::get_preset_name_by_alias( const Preset::Type& preset_type, const std::string& alias) const
{
    // there are not aliases for Printers profiles
    if (preset_type == Preset::TYPE_PRINTER || preset_type == Preset::TYPE_INVALID)
        return alias;

    if (preset_type == Preset::TYPE_FILAMENT) {
        const std::string& preset_name = filaments.get_preset_name_by_alias(alias);
        if (preset_name != alias)
            return preset_name;
        static thread_local std::string material_alias_preset_name;
        material_alias_preset_name = get_filament_preset_name_by_material_alias(alias);
        return material_alias_preset_name.empty() ? alias : material_alias_preset_name;
    }

    const PresetCollection& presets = preset_type == Preset::TYPE_PRINT     ? prints :
                                      preset_type == Preset::TYPE_SLA_PRINT ? sla_prints :
                                      sla_materials;

    return presets.get_preset_name_by_alias(alias);
}

std::string PresetBundle::get_preset_display_name_with_material_alias(const Preset::Type& preset_type, const Preset& preset) const
{
    if (preset_type != Preset::TYPE_FILAMENT)
        return preset.label(false);
    return MaterialListManager::instance().display_name_with_material_alias(preset, false);
}

std::string PresetBundle::get_filament_preset_name_by_material_alias(const std::string& alias) const
{
    const std::deque<Preset>& presets = filaments.get_presets();
    const size_t selected_idx = filaments.get_selected_idx();
    for (size_t idx = 0; idx < presets.size(); ++idx) {
        const Preset& preset = presets[idx];
        if (preset.is_system && preset.is_visible && (preset.is_compatible || idx == selected_idx) &&
            MaterialListManager::instance().material_alias_matches_preset_name(preset.name, alias))
            return preset.name;
    }
    return std::string();
}
//BBS: get filament required hrc by filament type
const int PresetBundle::get_required_hrc_by_filament_type(const std::string& filament_type) const
{
    static std::unordered_map<std::string, int>filament_type_to_hrc;
    if (filament_type_to_hrc.empty()) {
        for (auto iter = filaments.m_presets.begin(); iter != filaments.m_presets.end(); iter++) {
            if (iter->vendor && iter->vendor->id == "BBL") {
                if (iter->config.has("filament_type") && iter->config.has("required_nozzle_HRC")) {
                    auto type = iter->config.opt_string("filament_type", 0);
                    auto hrc = iter->config.opt_int("required_nozzle_HRC", 0);
                    filament_type_to_hrc[type] = hrc;
                }
            }
        }
    }
    auto iter = filament_type_to_hrc.find(filament_type);
    if (iter != filament_type_to_hrc.end())
        return iter->second;
    else
        return 0;
}

//BBS: add project embedded preset logic
void PresetBundle::save_changes_for_preset(const std::string& new_name, Preset::Type type,
                                           const std::vector<std::string>& unselected_options, bool save_to_project)
{
    PresetCollection& presets = type == Preset::TYPE_PRINT          ? prints :
                                type == Preset::TYPE_SLA_PRINT      ? sla_prints :
                                type == Preset::TYPE_FILAMENT       ? filaments :
                                type == Preset::TYPE_SLA_MATERIAL   ? sla_materials : printers;

    // if we want to save just some from selected options
    if (!unselected_options.empty()) {
        // revert unselected options to the old values
        DynamicPrintConfig &edited = presets.get_edited_preset().config;
        const DynamicPrintConfig &reference = presets.get_selected_preset().config;
        if ((type == Preset::TYPE_PRINTER || type == Preset::TYPE_PRINT || type == Preset::TYPE_FILAMENT) &&
            (has_nozzle_type_parameters(edited) || has_nozzle_type_parameters(reference))) {
            const NozzleParameterTable table = type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
            const DynamicPrintConfig &printer = printers.get_edited_preset().config;
            copy_nozzle_parameter_options(edited, type == Preset::TYPE_PRINTER ? edited : printer,
                reference, type == Preset::TYPE_PRINTER ? reference : printer, table, unselected_options, true);
        } else {
            edited.apply_only(reference, unselected_options);
        }
    }

    // Save the preset into Slic3r::data_dir / presets / section_name / preset_name.ini
    //BBS: add project embedded preset logic
    //presets.save_current_preset(new_name);
    presets.save_current_preset(new_name, false, save_to_project);
    // Mark the print & filament enabled if they are compatible with the currently selected preset.
    // If saving the preset changes compatibility with other presets, keep the now incompatible dependent presets selected, however with a "red flag" icon showing that they are no more compatible.
    update_compatible(PresetSelectCompatibleType::Never);

    if (type == Preset::TYPE_FILAMENT) {
        // synchronize the first filament presets.
        set_filament_preset(0, filaments.get_selected_preset_name());
    }
}

void PresetBundle::load_installed_filaments(AppConfig &config)
{
    //if (! config.has_section(AppConfig::SECTION_FILAMENTS)
    //    || config.get_section(AppConfig::SECTION_FILAMENTS).empty()) {
        // Compatibility with the PrusaSlicer 2.1.1 and older, where the filament profiles were not installable yet.
        // Find all filament profiles, which are compatible with installed printers, and act as if these filament profiles
        // were installed.
        std::unordered_set<const Preset*> compatible_filaments;
        for (const Preset &printer : printers)
            if (printer.is_visible && printer.printer_technology() == ptFFF && printer.vendor && (!printer.vendor->models.empty())) {
                bool add_default_materials = true;
                if (config.has_section(AppConfig::SECTION_FILAMENTS))
                {
                    const std::map<std::string, std::string>& installed_filament = config.get_section(AppConfig::SECTION_FILAMENTS);
                    for (auto filament_iter : installed_filament)
                    {
                        Preset* filament = filaments.find_preset(filament_iter.first, false, true);
                        if (filament && is_compatible_with_printer(PresetWithVendorProfile(*filament, filament->vendor), PresetWithVendorProfile(printer, printer.vendor)))
                        {
                            //already has compatible filament
                            add_default_materials = false;
                            break;
                        }
                    }
                }

                if (!add_default_materials)
                    continue;

                const VendorProfile::PrinterModel *printer_model = PresetUtils::system_printer_model(printer);
                if (!printer_model) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": can not find printer_model for printer %1%")%printer.name;
                    continue;
                }
                for (auto default_filament: printer_model->default_materials)
                {
                    Preset* filament = filaments.find_preset(default_filament, false, true);
                    if (filament && filament->is_system)
                        compatible_filaments.insert(filament);
                }
                //const PresetWithVendorProfile printer_with_vendor_profile = printers.get_preset_with_vendor_profile(printer);
                //for (const Preset &filament : filaments)
                //  if (filament.is_system && is_compatible_with_printer(filaments.get_preset_with_vendor_profile(filament), printer_with_vendor_profile))
                //      compatible_filaments.insert(&filament);
            }
        // and mark these filaments as installed, therefore this code will not be executed at the next start of the application.
        for (const auto &filament: compatible_filaments)
            config.set(AppConfig::SECTION_FILAMENTS, filament->name, "true");
    //}

    for (auto &preset : filaments)
        preset.set_visible_from_appconfig(config);
}

void PresetBundle::load_installed_sla_materials(AppConfig &config)
{
    if (! config.has_section(AppConfig::SECTION_MATERIALS)) {
        std::unordered_set<const Preset*> comp_sla_materials;
		// Compatibility with the PrusaSlicer 2.1.1 and older, where the SLA material profiles were not installable yet.
		// Find all SLA material profiles, which are compatible with installed printers, and act as if these SLA material profiles
		// were installed.
        for (const Preset &printer : printers)
            if (printer.is_visible && printer.printer_technology() == ptSLA) {
				const PresetWithVendorProfile printer_with_vendor_profile = printers.get_preset_with_vendor_profile(printer);
				for (const Preset &material : sla_materials)
					if (material.is_system && is_compatible_with_printer(sla_materials.get_preset_with_vendor_profile(material), printer_with_vendor_profile))
						comp_sla_materials.insert(&material);
			}
		// and mark these SLA materials as installed, therefore this code will not be executed at the next start of the application.
		for (const auto &material: comp_sla_materials)
            config.set(AppConfig::SECTION_MATERIALS, material->name, "true");
    }

    for (auto &preset : sla_materials)
        preset.set_visible_from_appconfig(config);
}

void PresetBundle::sync_project_filament_mapping_count(size_t filament_count)
{
    if ((!m_single_nozzle_filaments.empty() && m_single_nozzle_filaments.size() != filament_count) ||
        (!m_multi_nozzle_filaments.empty() && m_multi_nozzle_filaments.size() != filament_count))
        invalidate_nozzle_mode_selection_snapshots();

    ConfigOptionInts *filament_map = project_config.option<ConfigOptionInts>("filament_map", true);
    filament_map->values.resize(filament_count, 1);

    ConfigOptionInts *filament_volume_map = project_config.option<ConfigOptionInts>("filament_volume_map", true);
    filament_volume_map->values.resize(filament_count, 0);
    // New slots are unselected; never copy another material's target diameter.
    project_config.option<ConfigOptionStrings>("filament_diameter_map", true)->values.resize(filament_count);
    if (auto *pending = project_config.option<ConfigOptionBools>("filament_replacement_pending"))
        pending->values.resize(filament_count, false);

    project_config.option<ConfigOptionInts>("filament_map_2", true)->values =
        build_filament_map_2(filament_map->values);

}

namespace {
std::string nozzle_source_string(const DynamicPrintConfig &config, const char *key)
{
    const auto *value = config.option<ConfigOptionString>(key);
    return value == nullptr ? std::string() : value->value;
}

double nozzle_source_diameter(const std::string &text)
{
    std::istringstream stream(text);
    stream.imbue(std::locale::classic());
    double diameter = 0.0;
    if (!(stream >> diameter) || !std::isfinite(diameter) || diameter <= 0.0 ||
        stream.peek() != std::char_traits<char>::eof())
        throw ConfigurationError("Invalid target nozzle diameter: " + text);
    return diameter;
}

bool nozzle_source_same_diameter(const std::string &a, const std::string &b)
{
    return std::abs(nozzle_source_diameter(a) - nozzle_source_diameter(b)) < EPSILON;
}

std::string nozzle_source_diameter_text(double diameter)
{
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << diameter;
    return stream.str();
}

DynamicPrintConfig nozzle_source_material_recipe(const DynamicPrintConfig &recipe, const DynamicPrintConfig &source,
                                                const std::string &recipe_name, const std::string &source_name)
{
    DynamicPrintConfig selected = recipe;
    // A diameter-specific recipe must not silently remove a material restriction.
    for (const std::string &key : filament_constraint_keys()) {
        const ConfigOption *before = source.option(key);
        const ConfigOption *after = selected.option(key);
        const ConfigOptionDef *definition = print_config_def.get(key);
        if (before == nullptr || definition == nullptr || definition->default_value.get() == nullptr ||
            *before == *definition->default_value)
            continue;
        if (after != nullptr && *after != *definition->default_value && *after != *before)
            throw ConfigurationError("Material recipes have conflicting restrictions: " + source_name + " / " + recipe_name);
        selected.set_key_value(key, before->clone());
    }
    return selected;
}

}

const DynamicPrintConfig &PresetBundle::nozzle_type_preset_config(const Preset &preset) const
{
    const PresetCollection *collection = preset.type == Preset::TYPE_PRINTER ? &printers :
        preset.type == Preset::TYPE_PRINT ? &prints : preset.type == Preset::TYPE_FILAMENT ? &filaments : nullptr;
    if (collection == nullptr) return preset.config;
    if (preset.name == collection->get_selected_preset_name()) {
        if (&preset == &collection->get_edited_preset())
            return preset.config;
        const Preset *baseline = collection->find_preset_baseline(preset.name);
        return &preset == baseline ? collection->get_edited_preset().config : preset.config;
    }
    const auto &edits = preset.type == Preset::TYPE_PRINTER ? m_nozzle_printer_edits :
        preset.type == Preset::TYPE_PRINT ? m_nozzle_process_edits : m_nozzle_filament_edits;
    if (edits.empty())
        return preset.config;
    const auto found = edits.find(preset.name);
    if (found == edits.end())
        return preset.config;
    // Explicit temporary presets (for example CLI overrides) own their supplied config.
    const Preset *baseline = collection->find_preset_baseline(preset.name);
    if (&preset != baseline && &preset != &collection->get_edited_preset())
        return preset.config;
    return found->second;
}

PresetCompatibilityResult PresetBundle::evaluate_nozzle_type_source_compatibility(const DynamicPrintConfig &config,
                                                                                 const Preset &printer, bool source_is_default) const
{
    if (has_nozzle_type_parameters(printer.config) != has_nozzle_type_parameters(config))
        return {PresetCompatibilityStatus::Incompatible, "Preset and printer nozzle parameter formats differ"};
    const auto direct = evaluate_compatibility_with_printer(config, printer, source_is_default);
    if (direct.status != PresetCompatibilityStatus::Incompatible) return direct;
    std::vector<std::string> equivalent_names;
    const auto *compatible = dynamic_cast<const ConfigOptionStrings *>(config.option("compatible_printers"));
    if (compatible != nullptr && !compatible->empty() && has_nozzle_type_parameters(printer.config)) {
        try {
            // User/embedded copies retain the authored model/base-diameter scope.
            // These aliases affect explicit lists only; expressions use the actual target.
            const std::string model = printer_model_identity(printer);
            const std::string diameter = nozzle_source_string(printer.config, "printer_variant");
            for (const std::string &name : compatible->values) {
                const Preset *source = printers.find_preset(name, false);
                if (source == nullptr) continue;
                const DynamicPrintConfig &source_config = nozzle_type_preset_config(*source);
                if (has_nozzle_type_parameters(source_config) && printer_model_identity(*source) == model &&
                    nozzle_source_same_diameter(nozzle_source_string(source_config, "printer_variant"), diameter)) {
                    equivalent_names.push_back(name);
                    break;
                }
            }
        } catch (const ConfigurationError &error) {
            return {PresetCompatibilityStatus::InvalidConfiguration, error.what()};
        }
    }
    return equivalent_names.empty() ? direct :
        evaluate_compatibility_with_printer(config, printer, source_is_default, equivalent_names);
}

PresetCompatibilityResult PresetBundle::evaluate_preset_compatibility(const Preset &preset, const Preset &printer,
                                                                     const Preset *process) const
{
    const DynamicPrintConfig &printer_config = nozzle_type_preset_config(printer);
    const FilamentRecipeView view(*this, preset, nozzle_type_preset_config(preset), printer_config);
    const DynamicPrintConfig &config = view.get();
    // Reject format mismatches immediately before making any temporary Preset copy.
    if (has_nozzle_type_parameters(printer_config) != has_nozzle_type_parameters(config))
        return {PresetCompatibilityStatus::Incompatible, "Preset and printer nozzle parameter formats differ"};
    std::optional<Preset> printer_override;
    const Preset *target = &printer;
    if (&printer_config != &printer.config) {
        printer_override.emplace(printer.type, printer.name, printer.is_default);
        printer_override->is_system = printer.is_system;
        printer_override->vendor = printer.vendor;
        printer_override->config = printer_config;
        target = &*printer_override;
    }
    PresetCompatibilityResult result = evaluate_nozzle_type_source_compatibility(config, *target, preset.is_default);
    if (result.is_compatible() && process != nullptr && preset.type == Preset::TYPE_FILAMENT) {
        const DynamicPrintConfig &process_config = nozzle_type_preset_config(*process);
        if (&process_config == &process->config) {
            result = evaluate_compatibility_with_print(config, *process, preset.is_default);
        } else {
            Preset process_target(process->type, process->name, process->is_default);
            process_target.is_system = process->is_system;
            process_target.config = process_config;
            result = evaluate_compatibility_with_print(config, process_target, preset.is_default);
        }
    }
    if (result.status == PresetCompatibilityStatus::InvalidConfiguration)
        result.diagnostic = "Invalid compatibility for " + preset.name + ": " + result.diagnostic;
    return result;
}

bool PresetBundle::nozzle_type_source_matches_printer(const DynamicPrintConfig &config, const std::string &name) const
{
    const Preset *source = printers.find_preset(name, false);
    if (source == nullptr)
        throw ConfigurationError("Printer preset not found: " + name);
    if (!has_nozzle_type_parameters(config))
        return false;
    const DynamicPrintConfig &printer_config = nozzle_type_preset_config(*source);
    if (!has_nozzle_type_parameters(printer_config)) return false;
    std::optional<Preset> target_override;
    if (&printer_config != &source->config) {
        target_override.emplace(source->type, source->name, source->is_default);
        target_override->is_system = source->is_system;
        target_override->vendor = source->vendor;
        target_override->config = printer_config;
        source = &*target_override;
    }
    const auto result = evaluate_nozzle_type_source_compatibility(config, *source, false);
    if (result.status == PresetCompatibilityStatus::InvalidConfiguration)
        throw ConfigurationError(result.diagnostic);
    return result.is_compatible();
}

const Preset *PresetBundle::try_find_nozzle_type_printer(const std::string &diameter, bool multi) const
{
    nozzle_source_diameter(diameter);
    const Preset &active = printers.get_edited_preset();
    const std::string model = nozzle_source_string(active.config, "printer_model");
    const std::string identity = printer_model_identity(active);
    auto matches = [&](const Preset &preset) {
        const auto &config = nozzle_type_preset_config(preset);
        if (!has_nozzle_type_parameters(config) || printer_model_identity(preset) != identity)
            return false;
        const std::string variant = nozzle_source_string(config, "printer_variant");
        return !variant.empty() && nozzle_source_same_diameter(variant, diameter) &&
               nozzle_preset_capabilities(config).allows_mode(multi);
    };
    if (matches(active))
        return &active;
    // A saved user copy must not make the authored diameter button ambiguous.
    // Explicitly named and currently selected user presets are handled before this search.
    for (bool system : {true, false}) {
        const Preset *found = nullptr;
        for (const Preset &preset : printers.get_presets()) {
            if (preset.is_default || preset.is_system != system || !matches(preset))
                continue;
            if (found != nullptr)
                throw ConfigurationError("Ambiguous printer preset for " + model + " / " + diameter);
            found = &preset;
        }
        if (found != nullptr) return found;
    }
    return nullptr;
}

const Preset &PresetBundle::find_nozzle_type_printer(const std::string &diameter, bool multi) const
{
    if (const Preset *preset = try_find_nozzle_type_printer(diameter, multi))
        return *preset;
    const std::string model = nozzle_source_string(printers.get_edited_preset().config, "printer_model");
    throw ConfigurationError("Missing printer preset for " + model + " / " + diameter);
}

void PresetBundle::project_nozzle_retraction_lengths(DynamicPrintConfig &runtime) const
{
    // Type rows may be shared by several diameters. Resolve the source by model
    // and diameter, then match the projected drive/flow name, never the row number.
    auto *lengths = runtime.option<ConfigOptionFloats>("retraction_length");
    const auto &diameters = runtime.option<ConfigOptionFloats>("nozzle_diameter")->values;
    const auto &types = runtime.option<ConfigOptionStrings>("printer_nozzle_types")->values;
    if (!lengths || lengths->size() != diameters.size() || types.size() != diameters.size())
        throw ConfigurationError("Incomplete physical nozzle retraction rows");

    const double base = primary_nozzle_diameter(runtime);
    std::map<double, const Preset *> sources;
    for (size_t i = 0; i < diameters.size(); ++i) {
        if (std::abs(diameters[i] - base) < EPSILON)
            continue; // Already projected from the active preset, including edits.
        auto [it, inserted] = sources.emplace(diameters[i], nullptr);
        if (inserted)
            it->second = try_find_nozzle_type_printer(nozzle_source_diameter_text(diameters[i]), false);
        if (!it->second)
            continue; // A standalone project may only supply the base preset.
        const auto &source = nozzle_type_preset_config(*it->second);
        const auto *rows = source.option<ConfigOptionStrings>("printer_nozzle_types");
        if (!rows)
            continue;
        const auto row = std::find(rows->values.begin(), rows->values.end(), types[i]);
        if (row == rows->values.end())
            continue;
        const int index = nozzle_type_parameter_value_index(source, NozzleParameterTable::Printer,
                                                           "retraction_length", size_t(row - rows->values.begin()));
        if (index >= 0)
            lengths->set_at(source.option("retraction_length"), i, size_t(index));
    }
}

bool PresetBundle::nozzle_type_recipe_matches(const Preset &recipe, const std::string &diameter) const
{
    if (!has_nozzle_type_parameters(FilamentRecipeView(*this, recipe).get()))
        return false;
    const Preset &active_printer = printers.get_edited_preset();
    // Single-diameter execution must use the current machine, including its edits.
    // Another same-diameter profile cannot satisfy a condition on its behalf.
    if (!multi_nozzle_diameter_mode_enabled(project_config) &&
        nozzle_source_same_diameter(nozzle_source_string(active_printer.config, "printer_variant"), diameter)) {
        const auto result = evaluate_preset_compatibility(recipe, active_printer, &prints.get_edited_preset());
        if (result.status == PresetCompatibilityStatus::InvalidConfiguration)
            throw ConfigurationError(result.diagnostic);
        return result.is_compatible();
    }

    // Other-diameter queries and multi-diameter recipes still need the target catalog.
    const std::string model = printer_model_identity(active_printer);
    for (const Preset &printer : printers.get_presets()) {
        const DynamicPrintConfig &printer_config = nozzle_type_preset_config(printer);
        if (!has_nozzle_type_parameters(printer_config) ||
            printer_model_identity(printer) != model)
            continue;
        const std::string variant = nozzle_source_string(printer_config, "printer_variant");
        if (variant.empty() || !nozzle_source_same_diameter(variant, diameter)) continue;
        const auto result = evaluate_preset_compatibility(recipe, printer, &prints.get_edited_preset());
        if (result.status == PresetCompatibilityStatus::InvalidConfiguration)
            throw ConfigurationError(result.diagnostic);
        if (result.is_compatible()) return true;
    }
    return false;
}

const Preset *PresetBundle::find_nozzle_type_filament_recipe_if_available(const Preset &source, const std::string &diameter) const
{
    nozzle_source_diameter(diameter);
    if (nozzle_type_recipe_matches(source, diameter))
        return &source;
    // A source without a shared material ID may still be a valid standalone recipe.
    // When it does not match, there is simply no sibling recipe to search for.
    if (source.filament_id.empty())
        return nullptr;
    // Match Bambu's first compatible sibling in preset order. A saved user
    // copy must not displace a system sibling or block a diameter change.
    for (bool same_category : { true, false }) {
        for (const Preset &recipe : filaments.get_presets()) {
            if (recipe.is_default || recipe.filament_id != source.filament_id ||
                (recipe.is_system == source.is_system) != same_category ||
                !nozzle_type_recipe_matches(recipe, diameter))
                continue;
            return &recipe;
        }
    }
    return nullptr;
}

const Preset &PresetBundle::find_nozzle_type_filament_recipe(const Preset &source, const std::string &diameter) const
{
    const Preset *recipe = find_nozzle_type_filament_recipe_if_available(source, diameter);
    if (recipe == nullptr)
        throw ConfigurationError("Missing material recipe: " + source.name + " / " + diameter);
    return *recipe;
}

const DynamicPrintConfig &PresetBundle::nozzle_type_filament_config(const Preset &preset) const
{
    if (preset.name == filaments.get_selected_preset_name())
        return filaments.get_edited_preset().config;
    const auto it = m_nozzle_filament_edits.find(preset.name);
    return it == m_nozzle_filament_edits.end() ? preset.config : it->second;
}

void PresetBundle::cache_nozzle_type_preset_edits(Preset::Type type)
{
    PresetCollection *collection = type == Preset::TYPE_PRINTER ? &printers :
        type == Preset::TYPE_PRINT ? &prints : type == Preset::TYPE_FILAMENT ? &filaments : nullptr;
    if (collection == nullptr ||
        !has_nozzle_type_parameters(collection->get_edited_preset().config))
        return;
    auto &edits = type == Preset::TYPE_PRINTER ? m_nozzle_printer_edits :
        type == Preset::TYPE_PRINT ? m_nozzle_process_edits : m_nozzle_filament_edits;
    edits[collection->get_selected_preset_name()] = collection->get_edited_preset().config;
}

void PresetBundle::restore_nozzle_type_preset_edits(Preset::Type type)
{
    PresetCollection *collection = type == Preset::TYPE_PRINTER ? &printers :
        type == Preset::TYPE_PRINT ? &prints : type == Preset::TYPE_FILAMENT ? &filaments : nullptr;
    if (collection == nullptr ||
        !has_nozzle_type_parameters(collection->get_edited_preset().config))
        return;
    const auto &edits = type == Preset::TYPE_PRINTER ? m_nozzle_printer_edits :
        type == Preset::TYPE_PRINT ? m_nozzle_process_edits : m_nozzle_filament_edits;
    const auto saved = edits.find(collection->get_selected_preset_name());
    if (saved != edits.end()) {
        collection->get_edited_preset().config = saved->second;
        collection->update_dirty();
    }
}

void PresetBundle::forget_nozzle_type_preset_edits(Preset::Type type, const std::string &name)
{
    for (auto it = m_nozzle_printer_switch_states.begin(); it != m_nozzle_printer_switch_states.end();) {
        if (it->second.sources.count({type, name}) != 0)
            it = m_nozzle_printer_switch_states.erase(it);
        else
            ++it;
    }
    if (type == Preset::TYPE_PRINTER) {
        m_nozzle_printer_edits.erase(name);
        m_extruder_mode_drafts.erase(name);
        if (m_multi_nozzle_printer == name) m_multi_nozzle_printer.clear();
        if (m_single_nozzle_printer == name) m_single_nozzle_printer.clear();
    } else if (type == Preset::TYPE_PRINT) {
        m_nozzle_process_edits.erase(name);
        if (m_single_nozzle_process == name) m_single_nozzle_process.clear();
        if (m_multi_nozzle_process == name) m_multi_nozzle_process.clear();
    } else if (type == Preset::TYPE_FILAMENT) {
        m_nozzle_filament_edits.erase(name);
        invalidate_nozzle_mode_selection_snapshots();
    }
}

void PresetBundle::select_nozzle_type_preset(PresetCollection &collection, const std::string &name,
                                            std::map<std::string, DynamicPrintConfig> &edits)
{
    edits[collection.get_selected_preset_name()] = collection.get_edited_preset().config;
    if (name == collection.get_selected_preset_name())
        return;
    const auto &presets = collection.get_presets();
    const auto selected = std::find_if(presets.begin(), presets.end(), [&](const Preset &preset) { return preset.name == name; });
    if (selected == presets.end())
        throw ConfigurationError("Cannot select nozzle preset: " + name);
    collection.select_preset(size_t(std::distance(presets.begin(), selected)));
    const auto saved = edits.find(name);
    if (saved != edits.end())
        collection.get_edited_preset().config = saved->second;
    collection.update_dirty();
}

static std::string nozzle_installation_section(const Preset &printer)
{
    return "nozzle_installation/" + nozzle_source_string(printer.config, "printer_model");
}

// System variants of the same machine share an installation. User copies
// and embedded presets only restore their own saved selection.
static const Preset *nozzle_history_source(const PresetBundle &bundle, const Preset &printer, const std::string &name)
{
    if (name.empty() || name == printer.name)
        return &printer;
    const Preset *saved = bundle.printers.find_preset_baseline(name);
    if (printer.is_system && saved && saved->is_system &&
        bundle.printer_model_identity(*saved) == bundle.printer_model_identity(printer))
        return saved;
    return nullptr;
}

// Older installations already store a process under each diameter-specific printer preset.
static std::string single_nozzle_process_section(const Preset &printer)
{
    return "single_nozzle_process/" + nozzle_source_string(printer.config, "printer_model");
}

const Preset *PresetBundle::preferred_nozzle_process(const Preset &printer, AppConfig *local_config) const
{
    if (local_config != nullptr) {
        std::string remembered;
        if (!local_config->get(single_nozzle_process_section(printer), printer.config.opt_string("printer_variant"), remembered))
            remembered = local_config->get_printer_setting(printer.name, PRESET_PRINT_NAME);
        const Preset *process = prints.find_preset(prints.canonical_preset_name(remembered), false);
        if (process != nullptr && !process->is_default && !process->is_project_embedded && !process->is_external &&
            evaluate_preset_compatibility(*process, printer).is_compatible() &&
            is_print_preset_compatible_with_nozzle_variants(*process, true))
            return process;
    }
    const auto name = nozzle_source_string(printer.config, "default_print_profile");
    const Preset *process = prints.find_preset(name, false);
    if (process != nullptr && has_nozzle_type_parameters(process->config) &&
        nozzle_type_source_matches_printer(nozzle_type_preset_config(*process), printer.name))
        return process;
    return nullptr;
}

static void copy_installed_nozzle_settings(const DynamicPrintConfig &source, DynamicPrintConfig &destination)
{
    for (const std::string &key : source.keys()) {
        // Each diameter preset declares its own supported variants.
        if (key != "extruder_variant_list" &&
            nozzle_type_parameter_storage(NozzleParameterTable::Printer, key) == NozzleTypeParameterStorage::Physical)
            destination.set_key_value(key, source.option(key)->clone());
    }
}

bool PresetBundle::synchronize_nozzle_type_preset_sources_impl(bool strict_recipes)
{
    if (!has_nozzle_type_parameters(printers.get_edited_preset().config))
        return false;
    const DynamicPrintConfig old_project = project_config;
    const std::string old_printer = printers.get_selected_preset_name();
    const std::string old_process = prints.get_selected_preset_name();
    const std::vector<std::string> old_filaments = filament_presets;
    const auto editor = std::find(old_filaments.begin(), old_filaments.end(), filaments.get_selected_preset_name());
    const size_t editor_slot = size_t(std::distance(old_filaments.begin(), editor));
    const bool multi = multi_nozzle_diameter_mode_enabled(project_config);
    const DynamicPrintConfig physical = printers.get_edited_preset().config;
    const std::string diameter = multi ? nozzle_preset_capabilities(physical).base_variant :
                                         nozzle_source_string(physical, "printer_variant");
    if (multi && diameter.empty())
        throw ConfigurationError("Missing multi_diameter_base_variant for " + old_printer);
    const std::string selected_printer = find_nozzle_type_printer(diameter, multi).name;
    select_nozzle_type_preset(printers, selected_printer, m_nozzle_printer_edits);
    copy_installed_nozzle_settings(physical, printers.get_edited_preset().config);
    // A named-printer restore may return to a previously edited shared base.
    if (m_extruder_mode_drafts.count(selected_printer))
        activate_extruder_mode(multi);
    const Preset &printer = printers.get_edited_preset();
    if (!has_nozzle_type_parameters(prints.get_edited_preset().config) ||
        !nozzle_type_source_matches_printer(prints.get_edited_preset().config, printer.name)) {
        const Preset *chosen = nullptr;
        const std::string alias = prints.get_edited_preset().alias;
        if (!alias.empty()) {
            for (const Preset &process : prints.get_presets()) {
                if (process.alias != alias)
                    continue;
                const auto edited = m_nozzle_process_edits.find(process.name);
                const DynamicPrintConfig &config = edited == m_nozzle_process_edits.end() ? process.config : edited->second;
                if (!has_nozzle_type_parameters(config) ||
                    !nozzle_type_source_matches_printer(config, printer.name))
                    continue;
                if (chosen != nullptr)
                    throw ConfigurationError("Ambiguous process preset for " + printer.name);
                chosen = &process;
            }
        }
        if (chosen == nullptr) {
            // Some diameters do not offer the current layer-height recipe.
            // Select their authored default while keeping the old edits in the mode snapshot.
            chosen = preferred_nozzle_process(printer);
        }
        if (chosen == nullptr)
            throw ConfigurationError("No unique process preset for " + printer.name);
        select_nozzle_type_preset(prints, chosen->name, m_nozzle_process_edits);
    }
    validate_nozzle_type_parameter_table(printer.config, NozzleParameterTable::Printer);
    validate_nozzle_type_parameter_table(prints.get_edited_preset().config, NozzleParameterTable::Process, &printer.config);
    auto *targets = project_config.option<ConfigOptionStrings>("filament_diameter_map", true);
    targets->values.resize(filament_presets.size());
    m_nozzle_filament_edits[filaments.get_selected_preset_name()] = filaments.get_edited_preset().config;
    const auto *pending = project_config.option<ConfigOptionBools>("filament_replacement_pending");
    for (size_t slot = 0; slot < filament_presets.size(); ++slot) {
        // A preset refresh may prepare the local recipe, but cannot accept
        // a different diameter on behalf of an imported material.
        if (!multi && !(pending && slot < pending->size() && pending->values[slot]))
            targets->values[slot] = diameter;
        const auto &recipe_diameter = multi ? targets->values[slot] : diameter;
        if (recipe_diameter.empty()) {
            if (strict_recipes)
                throw ConfigurationError("Choose a target diameter for filament " + std::to_string(slot + 1));
            continue;
        }
        const Preset *source = filaments.find_preset(filament_presets[slot], false);
        if (source == nullptr)
            throw ConfigurationError("Filament preset not found: " + filament_presets[slot]);
        const Preset *recipe = find_nozzle_type_filament_recipe_if_available(*source, recipe_diameter);
        if (recipe == nullptr) {
            if (strict_recipes)
                throw ConfigurationError("Missing material recipe: " + source->name + " / " + recipe_diameter);
            continue; // An unsupported spare may remain unresolved; configuration errors still propagate.
        }
        const FilamentRecipeView recipe_view(*this, *recipe);
        validate_nozzle_type_parameter_table(recipe_view.get(), NozzleParameterTable::Filament, &printer.config);
        if (recipe->name != source->name) {
            DynamicPrintConfig selected = nozzle_source_material_recipe(nozzle_type_filament_config(*recipe),
                nozzle_type_filament_config(*source), recipe->name, source->name);
            const std::string recipe_name = recipe->name;
            const bool active = source->name == filaments.get_selected_preset_name();
            m_nozzle_filament_edits[recipe_name] = std::move(selected);
            filament_presets[slot] = recipe_name;
            if (active) {
                select_nozzle_type_preset(filaments, recipe_name, m_nozzle_filament_edits);
            } else if (recipe_name == filaments.get_selected_preset_name()) {
                // Multiple slots may converge on the active recipe; readers prefer its edited copy.
                filaments.get_edited_preset().config = m_nozzle_filament_edits.at(recipe_name);
                filaments.update_dirty();
            }
        }
    }
    if (editor_slot < filament_presets.size())
        select_nozzle_type_preset(filaments, filament_presets[editor_slot], m_nozzle_filament_edits);
    validate_nozzle_type_parameter_state(project_config, filament_presets.size());
    return old_printer != printers.get_selected_preset_name() || old_process != prints.get_selected_preset_name() ||
        old_filaments != filament_presets || !old_project.diff(project_config).empty();
}

// Lightweight RAII rollback guard for nozzle-mode and nozzle-variant transitions.
// Preserves strong exception safety without deep-copying the entire PresetBundle
// (all system/user presets across every collection and vendor map).
class PresetBundle::NozzleTransactionGuard
{
public:
    explicit NozzleTransactionGuard(PresetBundle &bundle)
        : m_bundle(bundle)
        , m_printers(bundle.printers)
        , m_prints(bundle.prints)
        , m_filaments(bundle.filaments)
        , m_is_belt_preset(bundle.m_is_belt_preset)
        , m_project_config(bundle.project_config)
        , m_filament_presets(bundle.filament_presets)
        , m_nozzle_printer_edits(bundle.m_nozzle_printer_edits)
        , m_extruder_mode_drafts(bundle.m_extruder_mode_drafts)
        , m_nozzle_process_edits(bundle.m_nozzle_process_edits)
        , m_nozzle_filament_edits(bundle.m_nozzle_filament_edits)
        , m_single_nozzle_printer(bundle.m_single_nozzle_printer)
        , m_single_nozzle_process(bundle.m_single_nozzle_process)
        , m_single_nozzle_targets(bundle.m_single_nozzle_targets)
        , m_single_nozzle_filaments(bundle.m_single_nozzle_filaments)
        , m_single_nozzle_mapping(bundle.m_single_nozzle_mapping)
        , m_single_nozzle_flows(bundle.m_single_nozzle_flows)
        , m_multi_nozzle_printer(bundle.m_multi_nozzle_printer)
        , m_multi_nozzle_process(bundle.m_multi_nozzle_process)
        , m_multi_nozzle_targets(bundle.m_multi_nozzle_targets)
        , m_multi_nozzle_filaments(bundle.m_multi_nozzle_filaments)
        , m_multi_nozzle_mapping(bundle.m_multi_nozzle_mapping)
        , m_multi_nozzle_flows(bundle.m_multi_nozzle_flows)
        , m_preserve_project_filament_mapping(bundle.m_preserve_project_filament_mapping)
        , m_project_filament_mapping_pending(bundle.m_project_filament_mapping_pending)
        , m_pending_filament_mapping_mode(bundle.m_pending_filament_mapping_mode)
    {}

    ~NozzleTransactionGuard()
    {
        if (!m_committed)
            rollback();
    }

    NozzleTransactionGuard(const NozzleTransactionGuard &) = delete;
    NozzleTransactionGuard &operator=(const NozzleTransactionGuard &) = delete;

    void commit() { m_committed = true; }

    const DynamicPrintConfig &saved_project_config() const { return m_project_config; }
    const std::vector<std::string> &saved_filament_presets() const { return m_filament_presets; }

private:
    struct CollectionState
    {
        size_t idx_selected = 0;
        Preset edited_preset;
        Preset saved_preset;
        bool selected_dirty = false;
        std::vector<bool> default_visible;

        explicit CollectionState(const PresetCollection &col)
            : idx_selected(col.m_idx_selected)
            , edited_preset(col.m_edited_preset)
            , saved_preset(col.m_saved_preset)
            , selected_dirty(col.m_idx_selected < col.m_presets.size() && col.m_presets[col.m_idx_selected].is_dirty)
        {
            const size_t n_def = std::min(col.m_num_default_presets, col.m_presets.size());
            default_visible.resize(n_def);
            for (size_t i = 0; i < n_def; ++i)
                default_visible[i] = col.m_presets[i].is_visible;
        }

        void restore(PresetCollection &col)
        {
            if (col.m_idx_selected < col.m_presets.size())
                col.m_presets[col.m_idx_selected].is_dirty = false;
            col.m_idx_selected = idx_selected;
            col.m_edited_preset = std::move(edited_preset);
            col.m_saved_preset = std::move(saved_preset);
            if (idx_selected < col.m_presets.size())
                col.m_presets[idx_selected].is_dirty = selected_dirty;
            const size_t n_def = std::min(default_visible.size(), col.m_presets.size());
            for (size_t i = 0; i < n_def; ++i)
                col.m_presets[i].is_visible = default_visible[i];
        }
    };

    void rollback()
    {
        m_printers.restore(m_bundle.printers);
        m_prints.restore(m_bundle.prints);
        m_filaments.restore(m_bundle.filaments);
        m_bundle.m_is_belt_preset = m_is_belt_preset;
        m_bundle.project_config = std::move(m_project_config);
        m_bundle.filament_presets = std::move(m_filament_presets);
        m_bundle.m_nozzle_printer_edits = std::move(m_nozzle_printer_edits);
        m_bundle.m_extruder_mode_drafts = std::move(m_extruder_mode_drafts);
        m_bundle.m_nozzle_process_edits = std::move(m_nozzle_process_edits);
        m_bundle.m_nozzle_filament_edits = std::move(m_nozzle_filament_edits);
        m_bundle.m_single_nozzle_printer = std::move(m_single_nozzle_printer);
        m_bundle.m_single_nozzle_process = std::move(m_single_nozzle_process);
        m_bundle.m_single_nozzle_targets = std::move(m_single_nozzle_targets);
        m_bundle.m_single_nozzle_filaments = std::move(m_single_nozzle_filaments);
        m_bundle.m_single_nozzle_mapping = std::move(m_single_nozzle_mapping);
        m_bundle.m_single_nozzle_flows = std::move(m_single_nozzle_flows);
        m_bundle.m_multi_nozzle_printer = std::move(m_multi_nozzle_printer);
        m_bundle.m_multi_nozzle_process = std::move(m_multi_nozzle_process);
        m_bundle.m_multi_nozzle_targets = std::move(m_multi_nozzle_targets);
        m_bundle.m_multi_nozzle_filaments = std::move(m_multi_nozzle_filaments);
        m_bundle.m_multi_nozzle_mapping = std::move(m_multi_nozzle_mapping);
        m_bundle.m_multi_nozzle_flows = std::move(m_multi_nozzle_flows);
        m_bundle.m_preserve_project_filament_mapping = m_preserve_project_filament_mapping;
        m_bundle.m_project_filament_mapping_pending = m_project_filament_mapping_pending;
        m_bundle.m_pending_filament_mapping_mode = m_pending_filament_mapping_mode;
    }

    PresetBundle &m_bundle;
    bool m_committed = false;
    CollectionState m_printers;
    CollectionState m_prints;
    CollectionState m_filaments;
    bool m_is_belt_preset;
    DynamicPrintConfig m_project_config;
    std::vector<std::string> m_filament_presets;
    std::map<std::string, DynamicPrintConfig> m_nozzle_printer_edits;
    std::map<std::string, ExtruderModeDraft> m_extruder_mode_drafts;
    std::map<std::string, DynamicPrintConfig> m_nozzle_process_edits;
    std::map<std::string, DynamicPrintConfig> m_nozzle_filament_edits;
    std::string m_single_nozzle_printer;
    std::string m_single_nozzle_process;
    std::vector<std::string> m_single_nozzle_targets;
    std::vector<std::string> m_single_nozzle_filaments;
    std::vector<int> m_single_nozzle_mapping;
    std::vector<int> m_single_nozzle_flows;
    std::string m_multi_nozzle_printer;
    std::string m_multi_nozzle_process;
    std::vector<std::string> m_multi_nozzle_targets;
    std::vector<std::string> m_multi_nozzle_filaments;
    std::vector<int> m_multi_nozzle_mapping;
    std::vector<int> m_multi_nozzle_flows;
    bool m_preserve_project_filament_mapping;
    bool m_project_filament_mapping_pending;
    FilamentMapMode m_pending_filament_mapping_mode;
};

bool PresetBundle::synchronize_nozzle_type_preset_sources()
{
    if (!has_nozzle_type_parameters(printers.get_edited_preset().config))
        return false;
    NozzleTransactionGuard guard(*this);
    const bool changed = synchronize_nozzle_type_preset_sources_impl(false);
    // Even when no source selection changed, keep updated edit caches in place
    // without invalidating any existing GUI preset references.
    guard.commit();
    return changed;
}

// In multi-diameter mode the editor's recipe may differ from the process base.
// Repeated slots are usable only if they agree on the recipe diameter.
static double edited_recipe_diameter(const PresetBundle &bundle)
{
    const auto &printer = bundle.printers.get_edited_preset().config;
    if (!has_nozzle_type_parameters(printer))
        return 0.;
    if (!multi_nozzle_diameter_mode_enabled(bundle.project_config))
        return primary_nozzle_diameter(printer);
    const auto *targets = bundle.project_config.option<ConfigOptionStrings>("filament_diameter_map");
    const auto name = bundle.filaments.get_selected_preset_name();
    double diameter = 0.;
    for (size_t slot = 0; slot < bundle.filament_presets.size(); ++slot) {
        if (bundle.filament_presets[slot] != name)
            continue;
        if (!targets || slot >= targets->size() || targets->values[slot].empty())
            return 0.;
        const double current = nozzle_source_diameter(targets->values[slot]);
        if (diameter > 0. && std::abs(diameter - current) >= EPSILON)
            return 0.;
        diameter = current;
    }
    return diameter;
}

PrinterSwitchEdits PresetBundle::capture_printer_switch_edits(Preset::Type type, std::vector<std::string> options) const
{
    if (type != Preset::TYPE_PRINT && type != Preset::TYPE_FILAMENT)
        throw ConfigurationError("Invalid dependent preset for printer switch");
    const auto &collection = type == Preset::TYPE_PRINT ? prints : filaments;
    std::optional<Preset> reference;
    return {collection.get_edited_preset().config, collection.current_dirty_reference(reference).config,
            printers.get_edited_preset().config, std::move(options),
            type == Preset::TYPE_FILAMENT ? edited_recipe_diameter(*this) : 0.};
}

std::vector<std::string> PresetBundle::apply_printer_switch_edits(const std::map<Preset::Type, PrinterSwitchEdits> &edits)
{
    if (edits.empty())
        return {};
    // Roll back both presets, their remembered edits and the restored grouping together.
    NozzleTransactionGuard guard(*this);
    const auto &printer = printers.get_edited_preset().config;
    std::vector<std::string> skipped;
    for (const auto &[type, transfer] : edits) {
        if (type != Preset::TYPE_PRINT && type != Preset::TYPE_FILAMENT)
            throw ConfigurationError("Invalid dependent preset for printer switch");
        const bool process = type == Preset::TYPE_PRINT;
        auto &target = (process ? prints : filaments).get_edited_preset().config;
        const auto partial = transfer_printer_switch_options(target, printer,
            process ? NozzleParameterTable::Process : NozzleParameterTable::Filament,
            transfer, process ? 0. : edited_recipe_diameter(*this));
        skipped.insert(skipped.end(), partial.begin(), partial.end());
        cache_nozzle_type_preset_edits(type);
    }
    revalidate_nozzle_printer_switch_mapping();
    guard.commit();
    return skipped;
}

void PresetBundle::invalidate_nozzle_mode_selection_snapshots()
{
    m_single_nozzle_targets.clear();
    m_single_nozzle_filaments.clear();
    m_single_nozzle_mapping.clear();
    m_single_nozzle_flows.clear();
    m_multi_nozzle_targets.clear();
    m_multi_nozzle_filaments.clear();
    m_multi_nozzle_mapping.clear();
    m_multi_nozzle_flows.clear();
}

PresetBundle::PrinterSelection PresetBundle::printer_selection(bool capture_installation) const
{
    const Preset &printer = printers.get_edited_preset();
    PrinterSelection selection {printer.name, printer_model_identity(printer), printer.printer_technology(),
                                has_nozzle_type_parameters(printer.config), {}};
    // Ordinary preset switches also need the nozzle identity without an installation snapshot.
    selection.diameter = nozzle_source_string(printer.config, "printer_variant");
    if (selection.diameter.empty() && !selection.type_parameters && printers.get_selected_idx() < printers.get_presets().size()) {
        const auto *diameters = printers.get_selected_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
        if (diameters && diameters->size() == 1)
            selection.diameter = nozzle_source_diameter_text(diameters->values.front());
    }
    if (capture_installation && selection.type_parameters) {
        selection.multi_diameter = multi_nozzle_diameter_mode_enabled(project_config);
        selection.project_installation = m_project_nozzle_printer == printer.name;
        selection.embedded = printers.get_selected_preset().is_project_embedded;
        const int nozzle_count = get_printer_extruder_count();
        for (int nozzle = 0; nozzle < nozzle_count; ++nozzle)
            selection.installed_nozzles.push_back(get_selected_nozzle_variant(nozzle));
    }
    return selection;
}

bool PresetBundle::PrinterSelection::requires_nozzle_reset(const PrinterSelection &target) const
{
    return model != target.model || technology != target.technology || type_parameters != target.type_parameters ||
           (type_parameters && preset_name != target.preset_name);
}

void PresetBundle::reset_project_nozzle_state_for_printer_switch()
{
    // These selections belong to the previous machine, even in single-diameter mode.
    // Keep the per-preset edit caches: they are restored only by preset identity.
    const auto &target = printers.get_edited_preset().config;
    project_config.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value =
        nozzle_preset_capabilities(target).restore_multi(false);
    project_config.option<ConfigOptionStrings>("filament_diameter_map", true)->values.assign(filament_presets.size(), std::string());
    project_config.erase("filament_replacement_pending");
    invalidate_nozzle_mode_selection_snapshots();
    m_single_nozzle_printer.clear();
    m_single_nozzle_process.clear();
    m_multi_nozzle_printer.clear();
    m_multi_nozzle_process.clear();
    m_project_filament_mapping_pending = false;
    m_preserve_project_filament_mapping = false;
    m_pending_filament_mapping_mode = fmmAutoForSaving;

    if (printers.get_edited_preset().printer_technology() == ptFFF) {
        // Invalidate positions from the old machine. Rebuild against the target's
        // process and materials before refreshing the UI; ordinary printers use
        // their existing mapping rules, not a hard-coded first-nozzle assignment.
        project_config.option<ConfigOptionInts>("filament_map", true)->values.assign(filament_presets.size(), 0);
        project_config.option<ConfigOptionInts>("filament_map_2", true)->values.clear();
        project_config.option<ConfigOptionInts>("filament_volume_map", true)->values.assign(filament_presets.size(), int(nvtStandard));
        project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmAutoForSaving;
        sync_project_filament_mapping_mode();
    }
}

void PresetBundle::cache_nozzle_printer_switch_state()
{
    const Preset &printer = printers.get_edited_preset();
    if (!has_nozzle_type_parameters(printer.config) || printer.printer_technology() != ptFFF)
        return;
    const auto key = std::make_pair(printer_model_identity(printer), printer.name);
    try {
        // The caller has already applied the user's save/discard decision.
        cache_nozzle_type_preset_edits(Preset::TYPE_PRINTER);
        cache_nozzle_type_preset_edits(Preset::TYPE_PRINT);
        cache_nozzle_type_preset_edits(Preset::TYPE_FILAMENT);
        NozzlePrinterSwitchState saved;
        for (const char *name : {"multi_nozzle_diameter_mode", "filament_diameter_map", "filament_volume_map",
                                 "filament_map", "filament_map_mode", "filament_replacement_pending"})
            if (const ConfigOption *value = project_config.option(name))
                saved.selections.set_key_value(name, value->clone());
        validate_nozzle_type_parameter_state(saved.selections, filament_presets.size());
        const auto preset_identity = [](const Preset &preset) -> nlohmann::json {
            return {{"name", preset.name}, {"filament_id", preset.filament_id},
                    {"is_system", preset.is_system}, {"inherits", preset.inherits()}};
        };
        auto materials = nlohmann::json::array();
        auto marks = nlohmann::json::array();
        for (size_t slot = 0; slot < filament_presets.size(); ++slot) {
            const std::string &name = filament_presets[slot];
            const Preset *material = filaments.find_preset(name, false);
            if (material == nullptr)
                throw ConfigurationError("Missing project material source: " + name);
            materials.push_back(preset_identity(*material));

            // Colours distinguish ordered slots when preset selection is not remembered.
            auto mark = nlohmann::json::array();
            for (const char *name : {"filament_colour", "filament_multi_colour", "filament_colour_type"}) {
                const auto *values = project_config.option<ConfigOptionStrings>(name);
                mark.push_back(values != nullptr && slot < values->size() ? values->values[slot] : std::string());
            }
            marks.push_back(std::move(mark));
        }
        const auto *nozzles = printer.config.option<ConfigOptionFloats>("nozzle_diameter");
        if (nozzles == nullptr || nozzles->empty())
            throw ConfigurationError("Missing physical nozzles while caching printer selections");
        const auto editor = std::find(filament_presets.begin(), filament_presets.end(), filaments.get_selected_preset_name());
        const size_t editor_slot = editor == filament_presets.end() ? 0 : size_t(std::distance(filament_presets.begin(), editor));
        const nlohmann::json metadata = {
            {"active", {{"printer", preset_identity(printer)}, {"process", preset_identity(prints.get_edited_preset())},
                        {"filaments", std::move(materials)}, {"editor_slot", editor_slot},
                        {"grouping_pending", m_project_filament_mapping_pending}, {"grouping_mode", int(m_pending_filament_mapping_mode)}}},
            {"single", {{"printer", m_single_nozzle_printer}, {"process", m_single_nozzle_process},
                        {"filaments", m_single_nozzle_filaments}, {"targets", m_single_nozzle_targets},
                        {"mapping", m_single_nozzle_mapping}, {"flows", m_single_nozzle_flows}}},
            {"multi", {{"printer", m_multi_nozzle_printer}, {"process", m_multi_nozzle_process}, {"filaments", m_multi_nozzle_filaments},
                       {"targets", m_multi_nozzle_targets}, {"mapping", m_multi_nozzle_mapping}, {"flows", m_multi_nozzle_flows}}},
            {"slot_marks", std::move(marks)}, {"nozzle_count", nozzles->size()}
        };
        const auto remember = [&](Preset::Type type, const std::string &name) {
            if (!name.empty()) saved.sources.emplace(type, name);
        };
        remember(Preset::TYPE_PRINTER, printer.name);
        remember(Preset::TYPE_PRINT, prints.get_selected_preset_name());
        for (const std::string &name : filament_presets) remember(Preset::TYPE_FILAMENT, name);
        remember(Preset::TYPE_PRINTER, m_single_nozzle_printer);
        remember(Preset::TYPE_PRINT, m_single_nozzle_process);
        remember(Preset::TYPE_PRINTER, m_multi_nozzle_printer);
        remember(Preset::TYPE_PRINT, m_multi_nozzle_process);
        for (const std::string &name : m_single_nozzle_filaments) remember(Preset::TYPE_FILAMENT, name);
        for (const std::string &name : m_multi_nozzle_filaments) remember(Preset::TYPE_FILAMENT, name);
        saved.metadata = metadata.dump();
        saved.preserve_mapping = m_preserve_project_filament_mapping;
        m_nozzle_printer_switch_states[key] = std::move(saved);
        BOOST_LOG_TRIVIAL(info) << "[PrinterSwitch] cached model=" << nozzle_source_string(printer.config, "printer_model")
            << ", preset=" << printer.name << ", multi=" << multi_nozzle_diameter_mode_enabled(project_config)
            << ", nozzles=" << printer.config.opt_serialize("nozzle_diameter")
            << ", targets=" << project_config.opt_serialize("filament_diameter_map")
            << ", mapping=" << project_config.opt_serialize("filament_map");
    } catch (const std::exception &error) {
        m_nozzle_printer_switch_states.erase(key);
        BOOST_LOG_TRIVIAL(warning) << "[PrinterSwitch] cannot cache preset=" << printer.name << ": " << error.what();
    }
}

bool PresetBundle::restore_nozzle_printer_switch_state(bool restore_preset_selections)
{
    const Preset &printer = printers.get_edited_preset();
    if (!has_nozzle_type_parameters(printer.config) || printer.printer_technology() != ptFFF)
        return false;
    const auto key = std::make_pair(printer_model_identity(printer), printer.name);
    const auto found = m_nozzle_printer_switch_states.find(key);
    if (found == m_nozzle_printer_switch_states.end())
        return false;
    const NozzlePrinterSwitchState saved = found->second;
    try {
        const auto metadata = nlohmann::json::parse(saved.metadata);
        const auto &active = metadata.at("active");
        const auto &materials = active.at("filaments");
        const size_t saved_count = materials.size();
        const size_t count = filament_presets.size();
        if (!materials.is_array() || saved_count == 0 || count == 0)
            throw ConfigurationError("Missing material slots in printer return selections");
        if (restore_preset_selections && saved_count != count) {
            BOOST_LOG_TRIVIAL(warning) << "[PrinterSwitch] skip preset=" << key.second
                << ": remembered material slot count changed, saved=" << saved_count << ", current=" << count;
            return false;
        }
        const auto identity_matches = [](const nlohmann::json &identity, const Preset *preset) {
            return preset != nullptr && has_nozzle_type_parameters(preset->config) &&
                identity.at("name").get<std::string>() == preset->name &&
                identity.at("filament_id").get<std::string>() == preset->filament_id &&
                identity.at("is_system").get<bool>() == preset->is_system &&
                identity.at("inherits").get<std::string>() == preset->inherits();
        };
        if (!identity_matches(active.at("printer"), &printer))
            throw ConfigurationError("Printer source identity changed");
        const auto *nozzles = printer.config.option<ConfigOptionFloats>("nozzle_diameter");
        if (nozzles == nullptr || nozzles->size() != metadata.at("nozzle_count").get<size_t>())
            throw ConfigurationError("Physical nozzle count changed");
        validate_nozzle_type_parameter_state(saved.selections, saved_count);
        const auto *saved_targets = saved.selections.option<ConfigOptionStrings>("filament_diameter_map");
        const auto *saved_flows = saved.selections.option<ConfigOptionInts>("filament_volume_map");
        const auto *saved_mapping = saved.selections.option<ConfigOptionInts>("filament_map");
        const auto *saved_mode = saved.selections.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode");
        if (saved_targets == nullptr || (saved_targets->size() != 0 && saved_targets->size() != saved_count) ||
            saved_flows == nullptr || saved_flows->size() != saved_count || saved_mapping == nullptr || saved_mapping->size() != saved_count ||
            saved_mode == nullptr || saved_mode->value < fmmAutoForSaving || saved_mode->value > fmmManual)
            throw ConfigurationError("Incomplete printer return selections");
        for (int flow : saved_flows->values)
            if (flow < int(nvtStandard) || flow > int(nvtMaxNozzleVolumeType))
                throw ConfigurationError("Invalid flow in printer return selections");

        PresetBundle prepared(*this);
        const auto choose = [&](PresetCollection &collection, Preset::Type type, const std::string &name,
                                std::map<std::string, DynamicPrintConfig> &edits) {
            if (collection.get_selected_preset_name() == name)
                prepared.restore_nozzle_type_preset_edits(type);
            else
                prepared.select_nozzle_type_preset(collection, name, edits);
        };
        const bool saved_multi = multi_nozzle_diameter_mode_enabled(saved.selections);
        const std::string base = nozzle_source_string(prepared.printers.get_edited_preset().config, "printer_variant");
        std::vector<bool> matching_slots(count, restore_preset_selections);
        size_t editor_slot = 0;
        if (restore_preset_selections) {
            const std::string process = active.at("process").at("name").get<std::string>();
            if (!identity_matches(active.at("process"), prepared.prints.find_preset(process, false)))
                throw ConfigurationError("Process source identity changed");
            choose(prepared.prints, Preset::TYPE_PRINT, process, prepared.m_nozzle_process_edits);
            for (size_t slot = 0; slot < count; ++slot) {
                const std::string name = materials[slot].at("name").get<std::string>();
                if (!identity_matches(materials[slot], prepared.filaments.find_preset(name, false)))
                    throw ConfigurationError("Material source identity changed: " + name);
                prepared.filament_presets[slot] = name;
            }
            editor_slot = active.at("editor_slot").get<size_t>();
            if (editor_slot >= count)
                throw ConfigurationError("Invalid material editor in printer return selections");
            choose(prepared.filaments, Preset::TYPE_FILAMENT, prepared.filament_presets[editor_slot], prepared.m_nozzle_filament_edits);
        } else {
            const auto editor = std::find(filament_presets.begin(), filament_presets.end(), filaments.get_selected_preset_name());
            if (editor != filament_presets.end()) editor_slot = size_t(std::distance(filament_presets.begin(), editor));
            const auto &marks = metadata.at("slot_marks");
            if (!marks.is_array() || marks.size() != saved_count)
                throw ConfigurationError("Missing ordered material slot identities");
            // A material count change invalidates ordered slot history, not the
            // printer's mode. Keep every current material and rebuild its grouping.
            if (saved_count == count) {
                std::vector<std::string> old_tokens, current_tokens;
                for (size_t slot = 0; slot < count; ++slot) {
                    const auto &identity = materials[slot];
                    old_tokens.push_back(nlohmann::json::array({identity.at("name"), identity.at("filament_id"),
                        identity.at("is_system"), identity.at("inherits"), marks[slot]}).dump());
                    const Preset *current = prepared.filaments.find_preset(prepared.filament_presets[slot], false);
                    auto mark = nlohmann::json::array();
                    for (const char *name : {"filament_colour", "filament_multi_colour", "filament_colour_type"}) {
                        const auto *values = prepared.project_config.option<ConfigOptionStrings>(name);
                        mark.push_back(values != nullptr && slot < values->size() ? values->values[slot] : std::string());
                    }
                    current_tokens.push_back(current == nullptr ? std::string() : nlohmann::json::array(
                        {current->name, current->filament_id, current->is_system, current->inherits(), mark}).dump());
                    if (!current || marks[slot] != mark) continue;
                    // A single-diameter printer temporarily selects the base recipe.
                    // Resolve only system siblings. Keep the original tokens above
                    // so duplicate slots cannot inherit one another's assignments.
                    const Preset *source = current;
                    if (saved_multi && current->is_system && identity.at("is_system").get<bool>() &&
                        !current->filament_id.empty() && identity.at("filament_id") == current->filament_id &&
                        identity.at("name") != current->name && !saved_targets->empty() && !saved_targets->values[slot].empty() &&
                        !base.empty() && prepared.nozzle_type_recipe_matches(*current, base))
                        source = prepared.find_nozzle_type_filament_recipe_if_available(*current, saved_targets->values[slot]);
                    matching_slots[slot] = identity_matches(identity, source);
                }
                for (size_t slot = 0; slot < count; ++slot)
                    matching_slots[slot] = matching_slots[slot] &&
                        std::count(old_tokens.begin(), old_tokens.end(), old_tokens[slot]) == 1 &&
                        std::count(current_tokens.begin(), current_tokens.end(), current_tokens[slot]) == 1;
            }
        }
        const bool all_slots_match = std::all_of(matching_slots.begin(), matching_slots.end(), [](bool value) { return value; });
        const bool multi = nozzle_preset_capabilities(prepared.printers.get_edited_preset().config).restore_multi(saved_multi);
        prepared.project_config.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value = multi;
        auto *targets = prepared.project_config.option<ConfigOptionStrings>("filament_diameter_map", true);
        auto *flows = prepared.project_config.option<ConfigOptionInts>("filament_volume_map", true);
        auto *mapping = prepared.project_config.option<ConfigOptionInts>("filament_map", true);
        targets->values.resize(count);
        flows->values.resize(count, int(nvtStandard));
        mapping->values.resize(count, 0);
        for (size_t slot = 0; slot < count; ++slot) {
            if (matching_slots[slot]) {
                targets->values[slot] = saved_targets->empty() ? base : saved_targets->values[slot];
                flows->values[slot] = saved_flows->values[slot];
                mapping->values[slot] = saved_mapping->values[slot];
            } else if (targets->values[slot].empty()) {
                // The current source was selected for the target machine's single diameter.
                // Never borrow another material's remembered target or physical assignment.
                targets->values[slot] = base;
            }
        }
        prepared.project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = saved_mode->value;
        prepared.invalidate_nozzle_mode_selection_snapshots();
        prepared.m_single_nozzle_printer.clear();
        prepared.m_single_nozzle_process.clear();
        prepared.m_multi_nozzle_printer.clear();
        prepared.m_multi_nozzle_process.clear();
        if (all_slots_match && multi == saved_multi) {
            for (const auto &source : saved.sources) {
                const PresetCollection &collection = source.first == Preset::TYPE_PRINTER ? prepared.printers :
                    source.first == Preset::TYPE_PRINT ? prepared.prints : prepared.filaments;
                const Preset *preset = collection.find_preset(source.second, false);
                if (preset == nullptr || !has_nozzle_type_parameters(preset->config))
                    throw ConfigurationError("Missing printer return source: " + source.second);
            }
            const auto restore_mode = [&](const nlohmann::json &state, std::vector<std::string> &names,
                                          std::vector<std::string> &diameters, std::vector<int> &positions, std::vector<int> &volumes) {
                names = state.at("filaments").get<std::vector<std::string>>();
                diameters = state.at("targets").get<std::vector<std::string>>();
                positions = state.at("mapping").get<std::vector<int>>();
                volumes = state.at("flows").get<std::vector<int>>();
                if ((!names.empty() && names.size() != count) || (!diameters.empty() && diameters.size() != count) ||
                    (!positions.empty() && positions.size() != count) || (!volumes.empty() && volumes.size() != count))
                    throw ConfigurationError("Invalid mode return material slots");
            };
            const auto &single = metadata.at("single");
            const auto &multiple = metadata.at("multi");
            prepared.m_single_nozzle_printer = single.at("printer").get<std::string>();
            prepared.m_single_nozzle_process = single.at("process").get<std::string>();
            prepared.m_multi_nozzle_printer = multiple.value("printer", std::string());
            prepared.m_multi_nozzle_process = multiple.at("process").get<std::string>();
            restore_mode(single, prepared.m_single_nozzle_filaments, prepared.m_single_nozzle_targets,
                         prepared.m_single_nozzle_mapping, prepared.m_single_nozzle_flows);
            restore_mode(multiple, prepared.m_multi_nozzle_filaments, prepared.m_multi_nozzle_targets,
                         prepared.m_multi_nozzle_mapping, prepared.m_multi_nozzle_flows);
        }
        prepared.project_config.erase("filament_replacement_pending");
        if (const auto *flags = saved.selections.option<ConfigOptionBools>("filament_replacement_pending");
            flags && flags->size() == count) {
            auto &pending = prepared.project_config.option<ConfigOptionBools>("filament_replacement_pending", true)->values;
            pending = flags->values;
            for (size_t slot = 0; slot < count; ++slot)
                if (!matching_slots[slot])
                    pending[slot] = false;
        }
        prepared.m_project_filament_mapping_pending = all_slots_match && active.at("grouping_pending").get<bool>();
        const int pending_mode = active.at("grouping_mode").get<int>();
        if (pending_mode < int(fmmAutoForSaving) || pending_mode > int(fmmManual))
            throw ConfigurationError("Invalid pending printer grouping mode");
        prepared.m_pending_filament_mapping_mode = prepared.m_project_filament_mapping_pending
            ? FilamentMapMode(pending_mode) : saved_mode->value;
        prepared.m_preserve_project_filament_mapping = all_slots_match && saved.preserve_mapping;
        prepared.synchronize_nozzle_type_preset_sources_impl(false);
        if (prepared.printers.get_selected_preset_name() != key.second)
            throw ConfigurationError("Remembered mode no longer matches the selected printer source");
        // Source synchronization may choose a diameter sibling; keep the editor on its slot.
        choose(prepared.filaments, Preset::TYPE_FILAMENT, prepared.filament_presets[editor_slot], prepared.m_nozzle_filament_edits);
        prepared.revalidate_nozzle_printer_switch_mapping();
        validate_nozzle_type_parameter_state(prepared.project_config, count);
        if (uses_shared_flush_matrix(prepared))
            collapse_flush_matrix(prepared.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values,
                                  count, prepared.get_printer_extruder_count());
        *this = prepared;
        BOOST_LOG_TRIVIAL(info) << "[PrinterSwitch] restored model="
            << nozzle_source_string(printers.get_edited_preset().config, "printer_model") << ", preset=" << key.second
            << ", multi=" << multi_nozzle_diameter_mode_enabled(project_config)
            << ", selected_sources=" << restore_preset_selections << ", matched_slots="
            << std::count(matching_slots.begin(), matching_slots.end(), true) << "/" << count
            << ", nozzles=" << printers.get_edited_preset().config.opt_serialize("nozzle_diameter")
            << ", targets=" << project_config.opt_serialize("filament_diameter_map")
            << ", mapping=" << project_config.opt_serialize("filament_map");
        return true;
    } catch (const std::exception &error) {
        m_nozzle_printer_switch_states.erase(key);
        BOOST_LOG_TRIVIAL(warning) << "[PrinterSwitch] discarded invalid return state, preset=" << key.second << ": " << error.what();
        return false;
    }
}

// Keep a usable saved assignment. When it needs replacing, rank material risk
// before the process recommendation, as in resolve_effective_filament_map().
template<class IsUsable>
static int preferred_filament_nozzle(const FilamentCompatibilityMatrix &matrix, size_t filament,
                                     IsUsable usable, const std::vector<bool> &recommended)
{
    int chosen = -1;
    int best = std::numeric_limits<int>::max();
    for (size_t nozzle = 0; nozzle < matrix.nozzles.size(); ++nozzle) {
        const auto *candidate = matrix.result(filament, nozzle);
        if (candidate == nullptr || !usable(nozzle))
            continue;
        const int score = 2 * filament_compatibility_priority(candidate->status) +
            (nozzle < recommended.size() && recommended[nozzle] ? 0 : 1);
        if (score < best) {
            best = score;
            chosen = int(nozzle);
        }
    }
    return chosen;
}

void PresetBundle::revalidate_nozzle_printer_switch_mapping()
{
    if (!has_nozzle_type_parameters(printers.get_edited_preset().config))
        return;
    const auto compatibility = filament_compatibility_matrix();
    if (compatibility.empty())
        return;
    const auto process_allowed = get_print_preset_nozzle_compatibility(prints.get_edited_preset(), true);
    const auto process_recommended = get_print_preset_nozzle_compatibility(prints.get_edited_preset());
    auto *mapping = project_config.option<ConfigOptionInts>("filament_map", true);
    auto *flows = project_config.option<ConfigOptionInts>("filament_volume_map", true);
    mapping->values.resize(filament_presets.size(), 0);
    flows->values.resize(filament_presets.size(), int(nvtStandard));
    const bool independent = has_independent_nozzle_mapping(printers.get_edited_preset().config);
    const auto *replacements = project_config.option<ConfigOptionBools>("filament_replacement_pending");
    if (independent)
        mapping->values = compatibility.remap_compatible_nozzles(mapping->values, process_allowed, process_recommended);
    bool unresolved = false;
    for (size_t slot = 0; slot < filament_presets.size(); ++slot) {
        const auto usable = [&](size_t nozzle) {
            const auto *result = compatibility.result(slot, nozzle);
            return result != nullptr && result->can_use() && nozzle < process_allowed.size() && process_allowed[nozzle];
        };
        const int current = mapping->values[slot];
        if (replacements && slot < replacements->size() && replacements->values[slot]) {
            mapping->values[slot] = 0;
        } else if (current <= 0 || !usable(size_t(current - 1))) {
            // An independent remap already tried every safe position. Do not
            // turn a warning-only suggestion into an accepted assignment.
            mapping->values[slot] = independent ? 0 :
                preferred_filament_nozzle(compatibility, slot, usable, process_recommended) + 1;
        }
        unresolved |= mapping->values[slot] <= 0;
        if (!multi_nozzle_diameter_mode_enabled(project_config) && mapping->values[slot] > 0)
            flows->values[slot] = int(get_selected_nozzle_variant(size_t(mapping->values[slot] - 1)).nozzle_volume_type);
    }
    project_config.option<ConfigOptionInts>("filament_map_2", true)->values = build_filament_map_2(mapping->values);
    if (unresolved) {
        if (!m_project_filament_mapping_pending)
            m_pending_filament_mapping_mode = project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value;
        m_project_filament_mapping_pending = true;
        m_preserve_project_filament_mapping = false;
    }
    // Do not replace a restored manual grouping with AutoForSaving or clear a
    // previously pending confirmation just because its current candidates are valid.
}

void PresetBundle::synchronize_nozzle_type_filament_mapping()
{
    const auto compatibility = filament_compatibility_matrix();
    if (compatibility.empty())
        return;
    auto *mapping = project_config.option<ConfigOptionInts>("filament_map", true);
    auto *flows = project_config.option<ConfigOptionInts>("filament_volume_map", true);
    mapping->values.resize(filament_presets.size(), 0);
    flows->values.resize(filament_presets.size(), int(nvtStandard));
    const bool independent = has_independent_nozzle_mapping(printers.get_edited_preset().config);
    const auto *replacements = project_config.option<ConfigOptionBools>("filament_replacement_pending");
    for (size_t slot = 0; slot < filament_presets.size(); ++slot) {
        if (replacements && slot < replacements->size() && replacements->values[slot]) {
            mapping->values[slot] = 0;
            continue;
        }
        const int current = mapping->values[slot];
        const auto *existing = current > 0 ? compatibility.result(slot, size_t(current - 1)) : nullptr;
        if (existing == nullptr || !existing->can_use()) {
            const int chosen = preferred_filament_nozzle(compatibility, slot, [&](size_t nozzle) {
                const auto *candidate = compatibility.result(slot, nozzle);
                return candidate && (independent ? candidate->status == FilamentCompatibilityStatus::Allowed : candidate->can_use());
            }, {});
            // A spare without candidates stays unresolved or at its previous legal slot.
            // The compatibility matrix retains the error; never claim nozzle 1 is usable.
            if (chosen >= 0) mapping->values[slot] = chosen + 1;
            else if (current < 0 || size_t(current) > compatibility.nozzles.size()) mapping->values[slot] = 0;
        }
        if (!multi_nozzle_diameter_mode_enabled(project_config) && mapping->values[slot] > 0)
            flows->values[slot] = int(get_selected_nozzle_variant(size_t(mapping->values[slot] - 1)).nozzle_volume_type);
    }
    project_config.option<ConfigOptionInts>("filament_map_2", true)->values = build_filament_map_2(mapping->values);
    sync_project_filament_mapping_mode();
}

// Only the type-dependent extruder settings have separate edits. Never replace the
// physical rack, the motion table or the printer identity when changing modes.
void PresetBundle::activate_extruder_mode(bool multi)
{
    Preset &printer = printers.get_edited_preset();
    auto &config = printer.config;
    if (!nozzle_preset_capabilities(config).shares_base_between_modes())
        return;

    auto found = m_extruder_mode_drafts.find(printer.name);
    if (found == m_extruder_mode_drafts.end()) {
        // The first transition starts the destination mode from the saved preset.
        found = m_extruder_mode_drafts.emplace(printer.name,
            ExtruderModeDraft{!multi, printers.get_selected_preset().config}).first;
    }
    auto &draft = found->second;
    if (draft.active_multi == multi)
        return;

    std::vector<std::string> keys;
    for (const std::string &key : printer_options_with_variant_1) {
        if (nozzle_type_parameter_storage(NozzleParameterTable::Printer, key) == NozzleTypeParameterStorage::Type &&
            key != "hotend_cooling_rate" && key != "hotend_heating_rate" && key != "nozzle_flush_dataset" &&
            config.has(key) && draft.inactive.has(key))
            keys.push_back(key);
    }
    if (config.has("no_prime_tower_retract_restart_extra") && draft.inactive.has("no_prime_tower_retract_restart_extra"))
        keys.emplace_back("no_prime_tower_retract_restart_extra");

    DynamicPrintConfig outgoing;
    outgoing.apply_only(config, keys);
    outgoing.set_key_value("printer_nozzle_types", config.option("printer_nozzle_types")->clone());
    copy_nozzle_parameter_options(config, config, draft.inactive, draft.inactive, NozzleParameterTable::Printer, keys);
    draft.inactive = std::move(outgoing);
    draft.active_multi = multi;
    cache_nozzle_type_preset_edits(Preset::TYPE_PRINTER);
    printers.update_dirty();
}

bool PresetBundle::set_nozzle_diameter_mode(bool multi, const std::string &single_diameter, const std::string &printer_name,
                                           const std::vector<NozzleVariantInfo> *physical_nozzles, AppConfig *local_config,
                                           DynamicPrintConfig *validated_full_config)
{
    if (!has_nozzle_type_parameters(printers.get_edited_preset().config))
        throw ConfigurationError("Nozzle diameter modes require type-based presets");
    const auto capabilities = nozzle_preset_capabilities(printers.get_edited_preset().config);
    if (multi && !capabilities.supports_multi_diameter())
        throw ConfigurationError("Missing multi_diameter_base_variant for " + printers.get_selected_preset_name());
    const std::string identity = printer_model_identity(printers.get_edited_preset());
    NozzleTransactionGuard guard(*this);
    // The requested hardware may only be usable with the destination printer and process.
    const bool hardware_changed = physical_nozzles != nullptr && stage_physical_nozzle_variants(*physical_nozzles);
    const bool old_multi = multi_nozzle_diameter_mode_enabled(project_config);
    const bool was_shared = uses_shared_flush_matrix(*this);
    const std::string old_printer = printers.get_selected_preset_name();
    const std::string old_process = prints.get_selected_preset_name();
    const auto editor = std::find(filament_presets.begin(), filament_presets.end(), filaments.get_selected_preset_name());
    const size_t editor_slot = size_t(std::distance(filament_presets.begin(), editor));
    cache_nozzle_type_preset_edits(Preset::TYPE_FILAMENT);
    const Preset *remembered = printers.find_preset(m_single_nozzle_printer, false);
    if (remembered != nullptr && printer_model_identity(*remembered) != identity) {
        invalidate_nozzle_mode_selection_snapshots();
        m_single_nozzle_printer.clear();
        m_single_nozzle_process.clear();
        m_multi_nozzle_printer.clear();
        m_multi_nozzle_process.clear();
    }
    if (multi && !old_multi) {
        m_single_nozzle_printer = printers.get_selected_preset_name();
        m_single_nozzle_process = prints.get_selected_preset_name();
        m_single_nozzle_filaments = filament_presets;
        if (const auto *targets = project_config.option<ConfigOptionStrings>("filament_diameter_map"))
            m_single_nozzle_targets = targets->values;
        m_single_nozzle_targets.resize(filament_presets.size());
        if (const auto *mapping = project_config.option<ConfigOptionInts>("filament_map"))
            m_single_nozzle_mapping = mapping->values;
        m_single_nozzle_mapping.resize(filament_presets.size(), 0);
        if (const auto *flows = project_config.option<ConfigOptionInts>("filament_volume_map"))
            m_single_nozzle_flows = flows->values;
        m_single_nozzle_flows.resize(filament_presets.size(), int(nvtStandard));
        auto *targets = project_config.option<ConfigOptionStrings>("filament_diameter_map", true);
        targets->values.resize(filament_presets.size());
        for (std::string &target : targets->values)
            if (target.empty()) target = nozzle_source_string(printers.get_edited_preset().config, "printer_variant");
        // On the first entry, preserve the single-mode nozzle's actual flow.
        // Later visits keep the explicit multi-diameter choices stored in the project.
        if (m_multi_nozzle_filaments.empty()) {
            auto *flows = project_config.option<ConfigOptionInts>("filament_volume_map", true);
            flows->values.resize(filament_presets.size(), int(nvtStandard));
            const auto *mapping = guard.saved_project_config().option<ConfigOptionInts>("filament_map");
            const auto *installed = printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
            for (size_t slot = 0; mapping != nullptr && installed != nullptr && slot < flows->size() && slot < mapping->size(); ++slot) {
                const int physical = mapping->values[slot];
                if (physical > 0 && size_t(physical) <= installed->size())
                    flows->values[slot] = int(get_selected_nozzle_variant(size_t(physical - 1)).nozzle_volume_type);
            }
        }
    }
    if (!multi && old_multi) {
        // Park the multi-diameter values before loading a different single diameter.
        // This also handles projects opened directly in multi-diameter mode.
        activate_extruder_mode(false);
        m_multi_nozzle_printer = printers.get_selected_preset_name();
        m_multi_nozzle_process = prints.get_selected_preset_name();
        m_multi_nozzle_filaments = filament_presets;
        if (const auto *targets = project_config.option<ConfigOptionStrings>("filament_diameter_map"))
            m_multi_nozzle_targets = targets->values;
        m_multi_nozzle_targets.resize(filament_presets.size());
        if (const auto *mapping = project_config.option<ConfigOptionInts>("filament_map"))
            m_multi_nozzle_mapping = mapping->values;
        m_multi_nozzle_mapping.resize(filament_presets.size(), 0);
        if (const auto *flows = project_config.option<ConfigOptionInts>("filament_volume_map"))
            m_multi_nozzle_flows = flows->values;
        m_multi_nozzle_flows.resize(filament_presets.size(), int(nvtStandard));
    }
    project_config.set_key_value("multi_nozzle_diameter_mode", new ConfigOptionBool(multi));
    const auto &saved_filaments = multi ? m_multi_nozzle_filaments : m_single_nozzle_filaments;
    const auto &saved_targets = multi ? m_multi_nozzle_targets : m_single_nozzle_targets;
    const auto &saved_mapping = multi ? m_multi_nozzle_mapping : m_single_nozzle_mapping;
    const auto &saved_flows = multi ? m_multi_nozzle_flows : m_single_nozzle_flows;
    auto *mode_mapping = project_config.option<ConfigOptionInts>("filament_map", true);
    auto *mode_flows = project_config.option<ConfigOptionInts>("filament_volume_map", true);
    mode_mapping->values.resize(filament_presets.size(), 0);
    mode_flows->values.resize(filament_presets.size(), int(nvtStandard));
    auto *mode_targets = project_config.option<ConfigOptionStrings>("filament_diameter_map", true);
    mode_targets->values.resize(filament_presets.size());
    if (old_multi != multi && saved_filaments.size() == filament_presets.size()) {
        for (size_t slot = 0; slot < filament_presets.size(); ++slot) {
            const Preset *current = filaments.find_preset(filament_presets[slot], false);
            const Preset *saved = filaments.find_preset(saved_filaments[slot], false);
            if (current != nullptr && saved != nullptr &&
                (current->name == saved->name || (!current->filament_id.empty() && current->filament_id == saved->filament_id))) {
                filament_presets[slot] = saved->name;
                if (multi && slot < saved_targets.size()) mode_targets->values[slot] = saved_targets[slot];
                if (slot < saved_mapping.size()) mode_mapping->values[slot] = saved_mapping[slot];
                if (slot < saved_flows.size()) mode_flows->values[slot] = saved_flows[slot];
            }
        }
    }
    if (multi && !old_multi && !m_multi_nozzle_printer.empty()) {
        const Preset *saved = printers.find_preset(m_multi_nozzle_printer, false);
        const auto &current = printers.get_edited_preset().config;
        if (saved && printer_model_identity(*saved) == identity &&
            nozzle_preset_capabilities(saved->config).restore_multi(false) &&
            nozzle_source_same_diameter(nozzle_source_string(saved->config, "printer_variant"), capabilities.base_variant)) {
            const DynamicPrintConfig physical = current;
            select_nozzle_type_preset(printers, saved->name, m_nozzle_printer_edits);
            copy_installed_nozzle_settings(physical, printers.get_edited_preset().config);
        }
    }
    if (multi && !old_multi && !m_multi_nozzle_process.empty()) {
        const Preset *saved = prints.find_preset(m_multi_nozzle_process, false);
        const std::string base_printer = find_nozzle_type_printer(capabilities.base_variant, true).name;
        if (saved != nullptr && nozzle_type_source_matches_printer(nozzle_type_preset_config(*saved), base_printer))
            select_nozzle_type_preset(prints, saved->name, m_nozzle_process_edits);
    }
    if (!multi) {
        std::string target = single_diameter;
        const Preset *saved = old_multi ? printers.find_preset(m_single_nozzle_printer, false) : nullptr;
        if (saved && (printer_model_identity(*saved) != identity || !nozzle_preset_capabilities(saved->config).allows_mode(false)))
            saved = nullptr;
        if (target.empty())
            target = saved != nullptr ? nozzle_source_string(saved->config, "printer_variant") :
                nozzle_source_string(printers.get_edited_preset().config, "printer_variant");
        const DynamicPrintConfig physical = printers.get_edited_preset().config;
        const Preset *requested = printer_name.empty() ? nullptr : printers.find_preset(printer_name, false);
        if (!printer_name.empty() && (requested == nullptr ||
            !has_nozzle_type_parameters(requested->config) ||
            printer_model_identity(*requested) != identity ||
            !nozzle_source_same_diameter(nozzle_source_string(requested->config, "printer_variant"), target) ||
            !nozzle_preset_capabilities(requested->config).allows_mode(false)))
            throw ConfigurationError("Invalid printer preset for the selected single diameter");
        const std::string chosen = requested != nullptr ? requested->name :
            saved != nullptr && nozzle_source_same_diameter(nozzle_source_string(saved->config, "printer_variant"), target)
                ? saved->name : find_nozzle_type_printer(target, false).name;
        const std::string old_diameter = nozzle_source_string(physical, "printer_variant");
        select_nozzle_type_preset(printers, chosen, m_nozzle_printer_edits);
        copy_installed_nozzle_settings(physical, printers.get_edited_preset().config);
        if (!single_diameter.empty() && (old_multi || !nozzle_source_same_diameter(target, old_diameter))) {
            if (const Preset *process = preferred_nozzle_process(printers.get_edited_preset(), local_config))
                select_nozzle_type_preset(prints, process->name, m_nozzle_process_edits);
        } else if (old_multi && single_diameter.empty()) {
            const Preset *process = prints.find_preset(m_single_nozzle_process, false);
            if (process != nullptr && nozzle_type_source_matches_printer(nozzle_type_preset_config(*process), chosen))
                select_nozzle_type_preset(prints, process->name, m_nozzle_process_edits);
        }
    }
    // A spare material may have no recipe for the new diameter. Keep it and its
    // compatibility error instead of blocking the mode switch or changing its identity.
    const bool changed = synchronize_nozzle_type_preset_sources_impl(false);
    if (multi && !old_multi)
        activate_extruder_mode(true);
    if (editor_slot < filament_presets.size())
        select_nozzle_type_preset(filaments, filament_presets[editor_slot], m_nozzle_filament_edits);
    synchronize_nozzle_type_filament_mapping();
    // Keep one table across shared modes. Only expand it when returning to per-nozzle tables.
    if (old_multi != multi) {
        if (uses_shared_flush_matrix(*this))
            collapse_flush_matrix(project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values,
                                  filament_presets.size(), get_printer_extruder_count());
        else if (was_shared)
            migrate_flush_volume_matrix_for_nozzle_count_change(1, get_printer_extruder_count());
    }
    if (!hardware_changed && !changed && old_multi == multi &&
        printers.get_selected_preset_name() == old_printer &&
        prints.get_selected_preset_name() == old_process &&
        project_config.diff(guard.saved_project_config()).empty())
        return false;

    complete_installed_nozzle_type_rows();
    if (validated_full_config != nullptr) {
        *validated_full_config = full_config();
        // A new rack or preset can change the flushing limits even if the nozzle IDs stay the same.
        if (hardware_changed || old_multi != multi || printers.get_selected_preset_name() != old_printer)
            refresh_remapped_flush_volumes(*this, *validated_full_config, {});
    }
    // A mode change may select a sibling preset while retaining the project's hardware.
    if (m_project_nozzle_printer == old_printer)
        m_project_nozzle_printer = printers.get_selected_preset_name();
    guard.commit();
    return true;
}

FilamentCompatibilityMatrix PresetBundle::filament_compatibility_matrix() const
{
    return filament_compatibility_matrix(nullptr);
}

FilamentCompatibilityMatrix PresetBundle::filament_compatibility_matrix(const DynamicPrintConfig* filament_config) const
{
    const auto &printer_config = printers.get_edited_preset().config;
    if (!supports_filament_nozzle_constraints(printer_config))
        return {};

    std::vector<PhysicalNozzleSpec> nozzles;
    const size_t nozzle_count = physical_nozzle_count(printer_config);
    const bool typed = has_nozzle_type_parameters(printer_config);
    nozzles.reserve(nozzle_count);
    const auto *variant_ids = printer_config.option<ConfigOptionStrings>("nozzle_variant_ids");
    const auto *variant_diameters = printer_config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const auto *variant_extruders = printer_config.option<ConfigOptionInts>("nozzle_variant_extruder_ids");
    const auto *variant_indices = printer_config.option<ConfigOptionInts>("nozzle_variant_indices");
    const auto *variant_flows = dynamic_cast<const ConfigOptionEnumsGeneric *>(printer_config.option("nozzle_variant_volume_types"));
    const auto *default_flows = dynamic_cast<const ConfigOptionEnumsGeneric *>(printer_config.option("default_nozzle_volume_type"));
    const bool has_metadata = variant_ids != nullptr && variant_diameters != nullptr && variant_extruders != nullptr &&
        !variant_ids->empty() && variant_ids->size() == variant_diameters->size() && variant_ids->size() == variant_extruders->size();
    for (size_t nozzle = 0; nozzle < nozzle_count; ++nozzle) {
        const NozzleVariantInfo selected = get_selected_nozzle_variant(nozzle);
        if (typed) {
            nozzles.push_back({PhysicalNozzleIndex(nozzle), selected.nozzle_diameter, int(selected.nozzle_volume_type)});
            continue;
        }
        int raw_flow = int(nvtStandard);
        if (printer_config.has("default_nozzle_volume_type")) {
            raw_flow = default_flows != nullptr && (default_flows->size() == 1 || default_flows->size() == nozzle_count)
                ? default_flows->values[default_flows->size() == 1 ? 0 : nozzle] : -1;
        }
        // The legacy selector clamps invalid flow codes to Standard for display.
        // Preserve the selected source's raw code for the compatibility evaluator.
        // A singleton is the registered legacy metadata default; it falls back
        // to the physical default just as get_nozzle_variants() does.
        if (has_metadata && printer_config.has("nozzle_variant_volume_types")) {
            int fallback_index = 0;
            for (size_t row = 0; row < variant_ids->size(); ++row) {
                if (variant_extruders->values[row] != int(nozzle + 1))
                    continue;
                const int variant_index = variant_indices != nullptr && variant_indices->size() == variant_ids->size()
                    ? variant_indices->values[row] : fallback_index;
                ++fallback_index;
                if (variant_ids->values[row] != selected.variant_id || variant_index != selected.variant_index)
                    continue;
                if (variant_flows != nullptr && variant_flows->size() == variant_ids->size())
                    raw_flow = variant_flows->values[row];
                else if (variant_flows == nullptr || variant_flows->size() != 1 ||
                         variant_flows->values.front() < int(nvtStandard) || variant_flows->values.front() > int(nvtMaxNozzleVolumeType))
                    raw_flow = -1;
                break;
            }
        }
        nozzles.push_back({PhysicalNozzleIndex(nozzle), selected.nozzle_diameter, raw_flow});
    }

    if (filament_config != nullptr) {
        DynamicPrintConfig rule;
        rule.apply_only(*filament_config, filament_constraint_keys(), true);
        return build_filament_compatibility_matrix({rule}, nozzles);
    }

    std::vector<DynamicPrintConfig> rules;
    std::vector<size_t> missing_presets;
    rules.reserve(filament_presets.size());
    for (const std::string &name : filament_presets) {
        // Match full_config(): find_preset returns the edited copy if selected.
        // Constraint fields belong to the real material, never a variant row.
        const Preset *preset = filaments.find_preset(name, false);
        if (preset != nullptr && filament_presets.size() == 1 && !typed)
            preset = &filaments.get_edited_preset();
        DynamicPrintConfig config;
        if (preset != nullptr)
            config.apply_only(typed ? nozzle_type_filament_config(*preset) : preset->config, filament_constraint_keys(), true);
        else
            missing_presets.push_back(rules.size());
        rules.emplace_back(std::move(config));
    }
    FilamentCompatibilityMatrix matrix = build_filament_compatibility_matrix(rules, nozzles);
    if (typed) {
        const auto *targets = project_config.option<ConfigOptionStrings>("filament_diameter_map");
        const bool multi = multi_nozzle_diameter_mode_enabled(project_config);
        const auto *drives = dynamic_cast<const ConfigOptionVector<int> *>(printer_config.option("extruder_type"));
        for (size_t slot = 0; slot < filament_presets.size(); ++slot) {
            try {
                const Preset *source = filaments.find_preset(filament_presets[slot], false);
                if (source == nullptr)
                    throw ConfigurationError("Filament preset not found: " + filament_presets[slot]);
                const std::string target = !multi
                    ? nozzle_source_string(printer_config, "printer_variant")
                    : targets != nullptr && slot < targets->size() ? targets->values[slot] : std::string();
                const Preset &recipe = find_nozzle_type_filament_recipe(*source, target);
                const FilamentRecipeView recipe_view(*this, recipe);
                const DynamicPrintConfig &recipe_config = recipe_view.get();
                // The source row was evaluated above. Only a diameter sibling can change its restrictions.
                if (recipe.name != source->name) {
                    DynamicPrintConfig rule;
                    rule.apply_only(recipe_config, filament_constraint_keys(), true);
                    rule = nozzle_source_material_recipe(rule, rules[slot], recipe.name, source->name);
                    auto candidates = build_filament_compatibility_matrix({rule}, nozzles);
                    matrix.results[slot] = std::move(candidates.results.front());
                    matrix.filament_errors[slot] = std::move(candidates.filament_errors.front());
                }
                if (matrix.results[slot].size() != nozzles.size())
                    continue;
                const auto selection = multi ? get_selected_filament_nozzle_variant(slot) : NozzleVariantInfo{};
                const double selected_diameter = multi ? selection.nozzle_diameter : nozzle_source_diameter(target);
                for (size_t nozzle = 0; nozzle < nozzles.size(); ++nozzle) {
                    auto &result = matrix.results[slot][nozzle];
                    result.filament_id = RealFilamentId(slot);
                    if (result.status == FilamentCompatibilityStatus::InvalidConfiguration)
                        continue;
                    if (std::abs(nozzles[nozzle].diameter - selected_diameter) >= EPSILON ||
                        (multi && nozzles[nozzle].volume_type != int(selection.nozzle_volume_type))) {
                        result.status = FilamentCompatibilityStatus::Forbidden;
                        if (multi) {
                            // The selected recipe cannot tell us whether another diameter's recipe is supported.
                            result.diagnostics = {{FilamentCompatibilityReason::SelectedNozzleMismatch, {}, {}, {},
                                FilamentNozzleVariant{selected_diameter, selection.nozzle_volume_type}}};
                        } else
                            result.diagnostics.push_back({FilamentCompatibilityReason::NozzleVariantNotAllowed, {}, {}, target});
                    } else if (drives == nullptr || (drives->size() != 1 && drives->size() != nozzles.size()) ||
                        find_nozzle_type_parameter_row(recipe_config, NozzleParameterTable::Filament,
                            ExtruderType(drives->values[drives->size() == 1 ? 0 : nozzle]),
                            NozzleVolumeType(nozzles[nozzle].volume_type)) < 0) {
                        result.status = FilamentCompatibilityStatus::InvalidConfiguration;
                        if (multi)
                            result.diagnostics = {{FilamentCompatibilityReason::MissingNozzleParameters}};
                        else
                            result.diagnostics.push_back({FilamentCompatibilityReason::NozzleVariantNotAllowed, {}, {}, "Missing material nozzle type"});
                    }
                }
            } catch (const ConfigurationError &error) {
                matrix.results[slot].clear();
                matrix.filament_errors[slot] = error.what();
            }
        }
    }
    for (size_t filament : missing_presets) {
        matrix.results[filament].clear();
        matrix.filament_errors[filament] = _u8L("Filament preset not found:") + " " + filament_presets[filament];
    }
    return matrix;
}

std::string PresetBundle::initialize_project_filament_mapping()
{
    m_project_filament_mapping_pending = false;
    m_preserve_project_filament_mapping = false;
    const Preset &printer_preset = printers.get_edited_preset();
    const auto *supports_mapping =
        printer_preset.config.option<ConfigOptionBool>("support_filament_nozzle_mapping");
    if (printer_preset.printer_technology() != ptFFF)
        return {};

    if (supports_mapping == nullptr || !supports_mapping->value) {
        sync_project_filament_mapping_mode();
        return {};
    }

    FilamentMapAutoInput input;
    input.filament_count = filament_presets.size();

    input.nozzle_count = physical_nozzle_count(printer_preset.config);
    input.nozzle_compatibility = get_print_preset_nozzle_compatibility(prints.get_edited_preset(), true);
    input.nozzle_recommendation = get_print_preset_nozzle_compatibility(prints.get_edited_preset());
    input.filament_nozzle_compatibility = filament_compatibility_matrix().statuses();
    input.preserve_unavailable_filaments = true;
    const auto *existing_map = project_config.option<ConfigOptionInts>("filament_map");

    std::string error;
    const std::vector<int> automatic_map = resolve_effective_filament_map(
        fmmAutoForSaving, existing_map == nullptr ? std::vector<int>() : existing_map->values, input, &error);
    if (!error.empty()) {
        sync_project_filament_mapping_mode();
        return error;
    }

    project_config.option<ConfigOptionInts>("filament_map", true)->values = automatic_map;
    project_config.option<ConfigOptionInts>("filament_map_2", true)->values =
        build_filament_map_2(automatic_map);
    auto *target_flows = project_config.option<ConfigOptionInts>("filament_volume_map", true);
    if (has_nozzle_type_parameters(printer_preset.config))
        target_flows->values.resize(automatic_map.size(), int(nvtStandard));
    else
        target_flows->values.assign(automatic_map.size(), 0);
    sync_project_filament_mapping_mode();
    return {};
}

void PresetBundle::sync_project_filament_mapping_mode()
{
    if (m_project_filament_mapping_pending) {
        project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value =
            m_pending_filament_mapping_mode;
        return;
    }
    const Preset &printer_preset = printers.get_edited_preset();
    const auto *supports_mapping =
        printer_preset.config.option<ConfigOptionBool>("support_filament_nozzle_mapping");
    if (printer_preset.printer_technology() != ptFFF)
        return;

    if (supports_mapping == nullptr || !supports_mapping->value) {
        const auto *nozzle_diameters =
            printer_preset.config.option<ConfigOptionFloats>("nozzle_diameter");
        const size_t nozzle_count = nozzle_diameters != nullptr ? nozzle_diameters->size() : 0;
        const std::vector<int> default_map = build_legacy_filament_map(filament_presets.size(), nozzle_count);
        project_config.option<ConfigOptionInts>("filament_map", true)->values = default_map;
        project_config.option<ConfigOptionInts>("filament_map_2", true)->values =
            build_filament_map_2(default_map);
        project_config.option<ConfigOptionInts>("filament_volume_map", true)->values =
            std::vector<int>(default_map.size(), 0);
        project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value =
            fmmAutoForSaving;
        m_preserve_project_filament_mapping = false;
        return;
    }

    if (!has_nozzle_type_parameters(printer_preset.config) || !m_preserve_project_filament_mapping) {
        const bool mixed_nozzles = has_mixed_selected_nozzle_variants();
        const FilamentMapMode mode = mixed_nozzles ? fmmManual : fmmAutoForSaving;
        project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = mode;
    }

    const auto *filament_map = project_config.option<ConfigOptionInts>("filament_map", false);
    if (filament_map == nullptr)
        return;

    project_config.option<ConfigOptionInts>("filament_map_2", true)->values =
        build_filament_map_2(filament_map->values);
    project_config.option<ConfigOptionInts>("filament_volume_map", true)->values.resize(
        filament_map->values.size(), 0);

}

std::string PresetBundle::printer_model_identity(const Preset &preset) const
{
    const Preset *current = &preset;
    std::set<std::string> visited;
    std::string model, vendor, root_name = preset.name;
    while (current != nullptr && visited.insert(current->name).second) {
        if (model.empty()) {
            const auto *value = current->config.option<ConfigOptionString>("printer_model");
            if (value != nullptr)
                model = value->value;
        }
        if (vendor.empty() && current->vendor != nullptr)
            vendor = current->vendor->id;
        root_name = current->name;
        const std::string parent = current->inherits();
        if (parent.empty())
            break;
        root_name = parent;
        current = printers.find_preset(parent, false);
    }
    // User preset names and nozzle variants do not identify a different machine model.
    // For third-party profiles without a model ID, use their common inheritance root.
    return model.empty() ? "preset:" + root_name : "model:" + vendor + "\n" + model;
}

double PresetBundle::default_flush_multiplier() const
{
    const auto *option = printers.get_edited_preset().config.option<ConfigOptionFloat>("default_flush_multiplier");
    return option && std::isfinite(option->value) && option->value >= 0.0 && option->value <= 3.0
        ? option->value : 1.0;
}

void PresetBundle::load_flush_multiplier(AppConfig &config)
{
    CNumericLocalesSetter locales_setter;
    double multiplier = default_flush_multiplier();
    const std::string saved = config.get_printer_setting(printers.get_selected_preset_name(), "flush_multiplier");
    if (!saved.empty()) {
        try {
            size_t parsed = 0;
            const double value = std::stod(saved, &parsed);
            if (parsed == saved.size() && std::isfinite(value) && value >= 0.0 && value <= 3.0)
                multiplier = value;
        } catch (const std::exception &) {
            // Invalid persisted values fall back to the current printer default.
        }
    }
    project_config.option<ConfigOptionFloat>("flush_multiplier")->value = multiplier;
}

void PresetBundle::restore_flush_multiplier_after_project_load(AppConfig &config,
    const std::string &previous_model, double previous_multiplier)
{
    restore_flush_multiplier_after_project_load(config, previous_model, previous_multiplier, -1.0);
}

void PresetBundle::restore_flush_multiplier_after_project_load(AppConfig &config,
    const std::string &previous_model, double previous_multiplier, double project_multiplier)
{
    restore_flush_multiplier_after_project_load(config, previous_model, previous_multiplier, project_multiplier, true);
}

void PresetBundle::restore_flush_multiplier_after_project_load(AppConfig &config,
    const std::string &previous_model, double previous_multiplier, double project_multiplier, bool is_native_project)
{
    // Only native projects can restore their saved flushing coefficient.
    if (is_native_project && std::isfinite(project_multiplier) && project_multiplier >= 0.0 && project_multiplier <= 3.0)
        project_config.option<ConfigOptionFloat>("flush_multiplier")->value = project_multiplier;
    else if (printer_model_identity(printers.get_edited_preset()) == previous_model)
        project_config.option<ConfigOptionFloat>("flush_multiplier")->value = previous_multiplier;
    else
        load_flush_multiplier(config);

    if (!is_native_project && printers.get_edited_preset().printer_technology() == ptFFF)
        recalc_flushing_volumes(*this);
}

void PresetBundle::save_flush_multiplier(AppConfig &config)
{
    // Only explicit user edits are remembered. Loading a project must not replace this preference.
    config.set_printer_setting(printers.get_selected_preset_name(), "flush_multiplier",
        project_config.option<ConfigOptionFloat>("flush_multiplier")->serialize());
}

void PresetBundle::update_selections(AppConfig &config)
{
    update_selections(config, true);
}

void PresetBundle::restore_printer_process(AppConfig &config)
{
    const auto name = config.get_printer_setting(printers.get_selected_preset_name(), PRESET_PRINT_NAME);
    prints.select_preset_by_name_strict(prints.canonical_preset_name(name));
}

void PresetBundle::update_selections(AppConfig &config, bool restore_flush_volumes)
{
    std::string initial_printer_profile_name = printers.get_selected_preset_name();
    std::string initial_filament_profile_name = config.get_printer_setting(initial_printer_profile_name, PRESET_FILAMENT_NAME);
    restore_printer_process(config);
    filaments.select_preset_by_name_strict(initial_filament_profile_name);

    // Load the names of the other filament profiles selected for a multi-material printer.
    // Load it even if the current printer technology is SLA.
    // The possibly excessive filament names will be later removed with this->update_multi_material_filament_presets()
    // once the FFF technology gets selected.
    this->filament_presets = { filaments.get_selected_preset_name() };
    for (unsigned int i = 1; i < 1000; ++ i) {
        char name[64];
        sprintf(name, "filament_%02u", i);
        auto f_name = config.get_printer_setting(initial_printer_profile_name, name);
        if (f_name.empty())
            break;
        this->filament_presets.emplace_back(remove_ini_suffix(f_name));
    }
    std::vector<std::string> filament_colors;
    auto f_colors = config.get_printer_setting(initial_printer_profile_name, "filament_colors");
    if (!f_colors.empty()) {
        boost::algorithm::split(filament_colors, f_colors, boost::algorithm::is_any_of(","));
    }
    filament_colors.resize(filament_presets.size(), "#56DF3D");
    project_config.option<ConfigOptionStrings>("filament_colour")->values = filament_colors;
    sync_project_filament_mapping_count(filament_presets.size());

    std::vector<std::string> filament_multi_colors;
    auto saved_multi_colors = config.get_printer_setting(initial_printer_profile_name, "filament_multi_colors");
    if (!saved_multi_colors.empty())
        boost::algorithm::split(filament_multi_colors, saved_multi_colors, boost::algorithm::is_any_of(","));
    filament_multi_colors.resize(filament_presets.size());
    for (size_t i = 0; i < filament_multi_colors.size(); ++i)
        if (filament_multi_colors[i].empty()) filament_multi_colors[i] = filament_colors[i];
    project_config.option<ConfigOptionStrings>("filament_multi_colour")->values = filament_multi_colors;

    std::vector<std::string> filament_color_types;
    auto saved_color_types = config.get_printer_setting(initial_printer_profile_name, "filament_color_types");
    if (!saved_color_types.empty())
        boost::algorithm::split(filament_color_types, saved_color_types, boost::algorithm::is_any_of(","));
    filament_color_types.resize(filament_presets.size(), "1");
    project_config.option<ConfigOptionStrings>("filament_colour_type")->values = filament_color_types;
    std::vector<std::string> matrix;
    if (restore_flush_volumes && config.has_printer_setting(initial_printer_profile_name, "flush_volumes_matrix")) {
        boost::algorithm::split(matrix, config.get_printer_setting(initial_printer_profile_name, "flush_volumes_matrix"), boost::algorithm::is_any_of("|"));
        auto flush_volumes_matrix = matrix | boost::adaptors::transformed(boost::lexical_cast<double, std::string>);
        project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = std::vector<double>(flush_volumes_matrix.begin(), flush_volumes_matrix.end());
    }
    if (restore_flush_volumes && config.has_printer_setting(initial_printer_profile_name, "flush_volumes_vector")) {
        boost::algorithm::split(matrix, config.get_printer_setting(initial_printer_profile_name, "flush_volumes_vector"), boost::algorithm::is_any_of("|"));
        auto flush_volumes_vector = matrix | boost::adaptors::transformed(boost::lexical_cast<double, std::string>);
        project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values = std::vector<double>(flush_volumes_vector.begin(), flush_volumes_vector.end());
    }
    if (config.has_printer_setting(initial_printer_profile_name, "transmittance_matrix")) {
        boost::algorithm::split(matrix, config.get_printer_setting(initial_printer_profile_name, "transmittance_matrix"), boost::algorithm::is_any_of("|"));
        auto transmittance_matrix = matrix | boost::adaptors::transformed(boost::lexical_cast<double, std::string>);
        project_config.option<ConfigOptionFloats>("transmittance_matrix")->values = std::vector<double>(transmittance_matrix.begin(), transmittance_matrix.end());
    }

    // Update visibility of presets based on their compatibility with the active printer.
    // Always try to select a compatible print and filament preset to the current printer preset,
    // as the application may have been closed with an active "external" preset, which does not
    // exist.
    this->update_compatible(PresetSelectCompatibleType::Always);
    this->update_multi_material_filament_presets();

    std::string first_visible_filament_name;
    for (auto & fp : filament_presets) {
        if (auto it = filaments.find_preset_internal(fp); it == filaments.end() || !it->is_visible || !it->is_compatible) {
            if (first_visible_filament_name.empty())
                first_visible_filament_name = filaments.first_compatible().name;
            fp = first_visible_filament_name;
        }
    }

}

// Resolve all slots against the current profiles before changing any of them.
std::vector<NozzleVariantInfo> PresetBundle::resolve_nozzle_installation(const std::string &saved) const
{
    const auto ids = nlohmann::json::parse(saved, nullptr, false);
    if (!ids.is_array() || ids.size() != size_t(get_printer_extruder_count()))
        return {};

    std::vector<NozzleVariantInfo> resolved;
    for (const auto &id : ids) {
        if (!id.is_string())
            return {};
        const auto variants = get_nozzle_variants(resolved.size());
        const auto it = std::find_if(variants.begin(), variants.end(), [&id](const NozzleVariantInfo &item) {
            return item.variant_id == id.get_ref<const std::string &>();
        });
        if (it == variants.end())
            return {};
        resolved.push_back(*it);
    }
    return resolved;
}

// Load selections (current print, current filaments, current printer) from config.ini
// This is done on application start up or after updates are applied.
void PresetBundle::load_selections(AppConfig &config, const PresetPreferences &preferred_selection)
{
    const bool reloading_printer = !printers.get_edited_preset().is_default;
    const PrinterSelection previous_printer = printer_selection(reloading_printer);
    const auto previous_bundle = previous_printer.installed_nozzles.empty() ? nullptr : std::make_unique<PresetBundle>(*this);
    load_selections(config, preferred_selection, reloading_printer ? &previous_printer : nullptr, previous_bundle.get());
}

bool PresetBundle::load_selections(AppConfig &config, const PresetPreferences &preferred_selection,
                                   const PrinterSelection *previous_printer, const PresetBundle *previous_bundle)
{
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": enter, preferred printer_model_id %1%")%preferred_selection.printer_model_id;
	// Update visibility of presets based on application vendor / model / variant configuration.
	this->load_installed_printers(config);

    // Update visibility of filament and sla material presets
    this->load_installed_filaments(config);
    this->load_installed_sla_materials(config);

    // Parse the initial print / filament / printer profile names.
    // std::string initial_sla_print_profile_name    = remove_ini_suffix(config.get("presets", PRESET_SLA_PRINT_NAME));
    // std::string initial_sla_material_profile_name = remove_ini_suffix(config.get("presets", PRESET_SLA_MATERIALS_NAME));
	std::string initial_printer_profile_name      = remove_ini_suffix(config.get("presets", PRESET_PRINTER_NAME));

    // Activate print / filament / printer profiles from either the config,
    // or from the preferred_model_id suggestion passed in by ConfigWizard.
    // If the printer profile enumerated by the config are not visible, select an alternate preset.
    // Do not select alternate profiles for the print / filament profiles as those presets
    // will be selected by the following call of this->update_compatible(PresetSelectCompatibleType::Always).

    const Preset *initial_printer = printers.find_preset(initial_printer_profile_name);
    // If executed due to a Config Wizard update, preferred_printer contains the first newly installed printer, otherwise nullptr.
    const Preset *preferred_printer = printers.find_system_preset_by_model_and_variant(preferred_selection.printer_model_id, preferred_selection.printer_variant);
    const bool installing_material_only = initial_printer && (!preferred_printer || initial_printer == preferred_printer);
    printers.select_preset_by_name(preferred_printer ? preferred_printer->name : initial_printer_profile_name, true);
    const PrinterSelection target_printer = printer_selection();
    const bool reload_nozzle_presets = previous_printer && (previous_printer->type_parameters || target_printer.type_parameters);
    const bool reset_nozzle_state = reload_nozzle_presets && previous_printer->requires_nozzle_reset(target_printer);
    if (reset_nozzle_state)
        reset_project_nozzle_state_for_printer_switch();

    // Model volumes reference these slots by index, even on a shared physical nozzle.
    const bool keep_project_slots = reload_nozzle_presets && previous_printer->technology == ptFFF &&
                                    target_printer.technology == ptFFF && !filament_presets.empty();

    // Restore the last nozzle choices only for a fresh project. A project with its own
    // variant selection keeps that selection when presets are reloaded.
    const int nozzle_count = get_printer_extruder_count();
    const auto* current_variant_ids = project_config.option<ConfigOptionStrings>("variant_id");
    const bool restore_installation = target_printer.type_parameters && !previous_printer;
    const auto history_section = nozzle_installation_section(printers.get_selected_preset());
    const bool use_history = restore_installation && nozzle_history_source(*this, printers.get_selected_preset(),
        config.get(history_section, "printer_preset")) != nullptr;
    std::vector<NozzleVariantInfo> saved_nozzles;
    if (nozzle_count > 1 && (restore_installation || (!target_printer.type_parameters && current_variant_ids &&
        current_variant_ids->values.size() == 1 && current_variant_ids->values.front().empty()))) {
        std::string saved;
        if (!use_history || !config.get(history_section, "slots", saved))
            saved = config.get_printer_setting(printers.get_selected_preset_name(), "selected_nozzle_variant_ids");
        auto resolved = resolve_nozzle_installation(saved);
        if (restore_installation)
            saved_nozzles = std::move(resolved);
        else if (!resolved.empty()) {
            std::vector<int> indices;
            std::vector<std::string> ids;
            for (const auto &nozzle : resolved) {
                indices.push_back(nozzle.variant_index);
                ids.push_back(nozzle.variant_id);
            }
            project_config.option<ConfigOptionInts>("variant_index", true)->values = std::move(indices);
            project_config.option<ConfigOptionStrings>("variant_id", true)->values = std::move(ids);
        }
    }
    CNumericLocalesSetter locales_setter;

    // Orca: load from orca_presets
    // const auto os_presets = config.get_machine_settings(initial_printer_profile_name);
    std::string initial_print_profile_name        = config.get_printer_setting(initial_printer_profile_name, PRESET_PRINT_NAME);
    std::string initial_filament_profile_name     = keep_project_slots ? filament_presets.front() :
        config.get_printer_setting(initial_printer_profile_name, PRESET_FILAMENT_NAME);

    //BBS: set default print/filament profiles to BBL's default setting
    if (preferred_printer)
    {
        const std::string& prefered_print_profile = preferred_printer->config.opt_string("default_print_profile");
        if ((!initial_print_profile_name.compare("Default Setting")) && (prefered_print_profile.size() > 0))
            initial_print_profile_name = prefered_print_profile;

        const std::vector<std::string>& prefered_filament_profiles = preferred_printer->config.option<ConfigOptionStrings>("default_filament_profile")->values;
        if ((!initial_filament_profile_name.compare("Default Filament")) && (prefered_filament_profiles.size() > 0))
            initial_filament_profile_name = prefered_filament_profiles[0];
    }

    // Selects the profile, leaves it to -1 if the initial profile name is empty or if it was not found.
    prints.select_preset_by_name_strict(prints.canonical_preset_name(initial_print_profile_name));
    filaments.select_preset_by_name_strict(initial_filament_profile_name);
	// sla_prints.select_preset_by_name_strict(initial_sla_print_profile_name);
    // sla_materials.select_preset_by_name_strict(initial_sla_material_profile_name);

    if (keep_project_slots)
        lastFilamentPresets = filament_presets;
    else
        load_filament_slots_from_config(config, initial_printer_profile_name);
    sync_project_filament_mapping_count(filament_presets.size());

    std::vector<std::string> matrix;
    if (config.has_printer_setting(initial_printer_profile_name, "flush_volumes_matrix")) {
        boost::algorithm::split(matrix, config.get_printer_setting(initial_printer_profile_name, "flush_volumes_matrix"), boost::algorithm::is_any_of("|"));
        auto flush_volumes_matrix = matrix | boost::adaptors::transformed(boost::lexical_cast<double, std::string>);
        project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = std::vector<double>(flush_volumes_matrix.begin(), flush_volumes_matrix.end());
    }
    if (config.has_printer_setting(initial_printer_profile_name, "flush_volumes_vector")) {
        boost::algorithm::split(matrix, config.get_printer_setting(initial_printer_profile_name, "flush_volumes_vector"), boost::algorithm::is_any_of("|"));
        auto flush_volumes_vector = matrix | boost::adaptors::transformed(boost::lexical_cast<double, std::string>);
        project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values = std::vector<double>(flush_volumes_vector.begin(), flush_volumes_vector.end());
    }
    if (config.has_printer_setting(initial_printer_profile_name, "transmittance_matrix")) {
        boost::algorithm::split(matrix, config.get_printer_setting(initial_printer_profile_name, "transmittance_matrix"), boost::algorithm::is_any_of("|"));
        auto transmittance_matrix = matrix | boost::adaptors::transformed(boost::lexical_cast<double, std::string>);
        project_config.option<ConfigOptionFloats>("transmittance_matrix")->values = std::vector<double>(transmittance_matrix.begin(), transmittance_matrix.end());
    }
    load_flush_multiplier(config);

    // Use the restored hardware to select a compatible process before checking its type rows.
    if (previous_bundle && !reset_nozzle_state) {
        try {
            stage_physical_nozzle_variants(previous_printer->installed_nozzles);
            update_compatible(PresetSelectCompatibleType::Always);
            complete_installed_nozzle_type_rows();
        } catch (const ConfigurationError &error) {
            BOOST_LOG_TRIVIAL(warning) << "Keeping previous presets and nozzle installation after failed reload for "
                                       << target_printer.preset_name << ": " << error.what();
            *this = *previous_bundle;
            return false;
        }
    } else {
        update_compatible(PresetSelectCompatibleType::Always);
        if (restore_installation) {
            const auto &machine = printers.get_selected_preset().config;
            const bool multi = nozzle_preset_capabilities(machine).restore_multi(
                use_history && config.get(history_section, "multi_diameter") == "true");
            if (!saved_nozzles.empty() || multi) {
                // Use the same atomic transition as the sidebar. Invalid or obsolete
                // hardware must leave the freshly loaded printer and process usable.
                try {
                    set_nozzle_diameter_mode(multi, nozzle_source_string(printers.get_selected_preset().config, "printer_variant"),
                                             printers.get_selected_preset_name(), saved_nozzles.empty() ? nullptr : &saved_nozzles, &config);
                } catch (const ConfigurationError &error) {
                    BOOST_LOG_TRIVIAL(warning) << "Cannot restore nozzle installation for " << target_printer.preset_name << ": " << error.what();
                }
            }
        }
    }
    this->update_multi_material_filament_presets();

    if (installing_material_only) {
        // Don't run the following code, as we want to activate default filament / SLA material profiles when installing and selecting a new printer.
        // Only run this code if just a filament / SLA material was installed by Config Wizard for an active Printer.
        auto printer_technology = printers.get_selected_preset().printer_technology();
        if (printer_technology == ptFFF && ! preferred_selection.filament.empty()) {
            std::string preferred_preset_name = get_preset_name_by_alias(Preset::Type::TYPE_FILAMENT, preferred_selection.filament);
            if (auto it = filaments.find_preset_internal(preferred_preset_name);
                it != filaments.end() && (it->name == preferred_preset_name ) && it->is_visible && it->is_compatible) {
                filaments.select_preset_by_name_strict(preferred_preset_name);
                this->filament_presets.front() = filaments.get_selected_preset_name();
            }
        } else if (printer_technology == ptSLA && ! preferred_selection.sla_material.empty()) {
            std::string preferred_preset_name = get_preset_name_by_alias(Preset::Type::TYPE_SLA_MATERIAL, preferred_selection.sla_material);
            if (auto it = sla_materials.find_preset_internal(preferred_preset_name);
                it != sla_materials.end() && it->is_visible && it->is_compatible)
                sla_materials.select_preset_by_name_strict(preferred_preset_name);
        }
    }

    std::string first_visible_filament_name;
    for (auto & fp : filament_presets) {
        if (auto it = filaments.find_preset_internal(fp); it == filaments.end() || !it->is_visible || !it->is_compatible) {
            if (first_visible_filament_name.empty())
                first_visible_filament_name = filaments.first_compatible().name;
            fp = first_visible_filament_name;
        }
    }

    if (reset_nozzle_state && target_printer.technology == ptFFF) {
        synchronize_nozzle_type_preset_sources();
        initialize_project_filament_mapping();
    }

    // Parse the initial physical printer name.
    std::string initial_physical_printer_name = remove_ini_suffix(config.get("presets", "physical_printer"));

    // Activate physical printer from the config
    if (!initial_physical_printer_name.empty())
        physical_printers.select_printer(initial_physical_printer_name);

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": finished, preferred printer_model_id %1%")%preferred_selection.printer_model_id;
    return true;
}

void PresetBundle::load_filament_slots_from_config(AppConfig &config, const std::string &printer_name)
{
    this->filament_presets = { filaments.get_selected_preset_name() };
    this->lastFilamentPresets    = {config.get_printer_setting(printer_name, "filament")};
    for (unsigned int i = 1; i < 1000; ++ i) {
        char name[64];
        sprintf(name, "filament_%02u", i);
        auto f_name = config.get_printer_setting(printer_name, name);
        if (f_name.empty())
            break;
        this->filament_presets.emplace_back(remove_ini_suffix(f_name));
        this->lastFilamentPresets.emplace_back(remove_ini_suffix(f_name));
    }
    std::vector<std::string> filament_colors;
    auto f_colors = config.get_printer_setting(printer_name, "filament_colors");
    if (!f_colors.empty()) {
        boost::algorithm::split(filament_colors, f_colors, boost::algorithm::is_any_of(","));
    }
    filament_colors.resize(filament_presets.size(), "#56DF3D");
    project_config.option<ConfigOptionStrings>("filament_colour")->values = filament_colors;

    std::vector<std::string> filament_multi_colors;
    auto saved_multi_colors = config.get_printer_setting(printer_name, "filament_multi_colors");
    if (!saved_multi_colors.empty())
        boost::algorithm::split(filament_multi_colors, saved_multi_colors, boost::algorithm::is_any_of(","));
    filament_multi_colors.resize(filament_presets.size());
    for (size_t i = 0; i < filament_multi_colors.size(); ++i)
        if (filament_multi_colors[i].empty()) filament_multi_colors[i] = filament_colors[i];
    project_config.option<ConfigOptionStrings>("filament_multi_colour")->values = filament_multi_colors;

    std::vector<std::string> filament_color_types;
    auto saved_color_types = config.get_printer_setting(printer_name, "filament_color_types");
    if (!saved_color_types.empty())
        boost::algorithm::split(filament_color_types, saved_color_types, boost::algorithm::is_any_of(","));
    filament_color_types.resize(filament_presets.size(), "1");
    project_config.option<ConfigOptionStrings>("filament_colour_type")->values = filament_color_types;
}

void PresetBundle::remember_nozzle_selection(AppConfig &config, bool save_installation)
{
    const Preset &printer = printers.get_selected_preset();
    const std::string model = nozzle_source_string(printer.config, "printer_model");
    if (model.empty() || !has_nozzle_type_parameters(printer.config))
        return;
    // A diameter selected from the grouped machine can be hidden in the wizard.
    // Startup selects presets by name only when their variant is enabled.
    if (printer.is_system && printer.vendor)
        config.set_variant(printer.vendor->id, model, printer.config.opt_string("printer_variant"), true);
    const auto section = nozzle_installation_section(printer);
    config.set(section, "multi_diameter", multi_nozzle_diameter_mode_enabled(project_config));
    config.set(section, "printer_preset", printer.is_project_embedded ? printer.inherits() : printer.name);
    if (save_installation) {
        nlohmann::json slots = nlohmann::json::array();
        for (int i = 0; i < get_printer_extruder_count(); ++i)
            slots.push_back(get_selected_nozzle_variant(size_t(i)).variant_id);
        config.set(section, "slots", slots.dump());
        m_project_nozzle_printer.clear();
    }
}

void PresetBundle::remember_single_nozzle_process(AppConfig &config) const
{
    const Preset &printer = printers.get_edited_preset();
    if (!has_nozzle_type_parameters(printer.config) || multi_nozzle_diameter_mode_enabled(project_config))
        return;
    const Preset &process = prints.get_selected_preset();
    const auto diameter = nozzle_source_string(printer.config, "printer_variant");
    if (!diameter.empty() && !process.is_default && !process.is_project_embedded && !process.is_external)
        config.set(single_nozzle_process_section(printer), diameter, process.name);
}

// Export selections (current print, current filaments, current printer) into config.ini
//BBS: change directories by design
void PresetBundle::export_selections(AppConfig &config)
{
	assert(this->printers.get_edited_preset().printer_technology() != ptFFF || filament_presets.size() >= 1);
	//assert(this->printers.get_edited_preset().printer_technology() != ptFFF || filament_presets.size() > 1 || filaments.get_selected_preset_name() == filament_presets.front());
    config.clear_section("presets");
    auto printer_name = printers.get_selected_preset_name();
    config.set("presets", PRESET_PRINTER_NAME, printer_name);
    std::string filamentName = filaments.get_selected_preset_name();
    config.set("presets", PRESET_FILAMENT_NAME, filamentName);
    std::string processName = prints.get_selected_preset_name();
    config.set("presets", PRESET_PRINT_NAME, processName);

    const Preset &printer = printers.get_edited_preset();
    if (has_nozzle_type_parameters(printer.config)) {
        const auto section = single_nozzle_process_section(printer);
        const auto diameter = nozzle_source_string(printer.config, "printer_variant");
        // Migrate once, before an automatic selection or a multi-diameter project
        // overwrites the legacy per-printer record.
        std::string previous;
        if (!diameter.empty() && !config.get(section, diameter, previous))
            config.set(section, diameter, config.get_printer_setting(printer_name, PRESET_PRINT_NAME));
    }

    const std::string selected_nozzle_variant_ids =
        config.get_printer_setting(printer_name, "selected_nozzle_variant_ids");
    std::string curr_bed_type = config.get_printer_setting(printer_name, "curr_bed_type");
    if (curr_bed_type.empty()) {
        Preset* preset = this->printers.find_preset(printer_name);
        if (preset)
        {
            BedType       _curr_bed_type     = preset->get_default_bed_type(this);
            if (_curr_bed_type) {
                int bed_type_index = (int) _curr_bed_type;
                curr_bed_type      = std::to_string(bed_type_index);
            }
        } 
        if (curr_bed_type.empty())
            curr_bed_type = config.get("curr_bed_type");
    }
    // Keep the explicit preference, not a possibly imported project value.
    const std::string saved_flush_multiplier = config.get_printer_setting(printer_name, "flush_multiplier");
    config.clear_printer_settings(printer_name);
    if (!saved_flush_multiplier.empty())
        config.set_printer_setting(printer_name, "flush_multiplier", saved_flush_multiplier);
    config.set_printer_setting(printer_name, PRESET_PRINTER_NAME, printer_name);
    config.set_printer_setting(printer_name, PRESET_PRINT_NAME, prints.get_selected_preset_name());

    Preset* preset = this->filaments.find_preset(filament_presets.front(),true);
    if(preset)
    {
        if(!preset->is_project_embedded)
            config.set_printer_setting(printer_name, PRESET_FILAMENT_NAME,     filament_presets.front());
    }
    config.set_printer_setting(printer_name, "curr_bed_type", curr_bed_type);
    if (!selected_nozzle_variant_ids.empty())
        config.set_printer_setting(printer_name, "selected_nozzle_variant_ids", selected_nozzle_variant_ids);
    for (unsigned i = 1; i < filament_presets.size(); ++i) {
        char name[64];
        assert(!filament_presets[i].empty());
        sprintf(name, "filament_%02u", i);
        preset = this->filaments.find_preset(filament_presets[i],true);
        if(!preset->is_project_embedded)
            config.set_printer_setting(printer_name, name, filament_presets[i]);
        else
            config.set_printer_setting(printer_name, name, "default");
    }
    CNumericLocalesSetter locales_setter;
    std::string           filament_colors = boost::algorithm::join(project_config.option<ConfigOptionStrings>("filament_colour")->values, ",");
    config.set_printer_setting(printer_name, "filament_colors", filament_colors);
    std::string filament_multi_colors = boost::algorithm::join(project_config.option<ConfigOptionStrings>("filament_multi_colour")->values, ",");
    config.set_printer_setting(printer_name, "filament_multi_colors", filament_multi_colors);
    std::string filament_color_types = boost::algorithm::join(project_config.option<ConfigOptionStrings>("filament_colour_type")->values, ",");
    config.set_printer_setting(printer_name, "filament_color_types", filament_color_types);
    std::string flush_volumes_matrix = boost::algorithm::join(project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values |
                                                             boost::adaptors::transformed(static_cast<std::string (*)(double)>(std::to_string)),
                                                         "|");
    config.set_printer_setting(printer_name, "flush_volumes_matrix", flush_volumes_matrix);
    std::string flush_volumes_vector = boost::algorithm::join(project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values |
                                                             boost::adaptors::transformed(static_cast<std::string (*)(double)>(std::to_string)),
                                                         "|");
    config.set_printer_setting(printer_name, "flush_volumes_vector", flush_volumes_vector);
    std::string transmittance_matrix_str = boost::algorithm::join(project_config.option<ConfigOptionFloats>("transmittance_matrix")->values |
                                                             boost::adaptors::transformed(static_cast<std::string (*)(double)>(std::to_string)),
                                                         "|");
    config.set_printer_setting(printer_name, "transmittance_matrix", transmittance_matrix_str);


    // BBS
    //config.set("presets", "sla_print",    sla_prints.get_selected_preset_name());
    //config.set("presets", "sla_material", sla_materials.get_selected_preset_name());
    //config.set("presets", "physical_printer", physical_printers.get_selected_full_printer_name());
    //BBS: add config related log
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": printer %1%, print %2%, filaments[0] %3% ")%printers.get_selected_preset_name() % prints.get_selected_preset_name() %filament_presets[0];
}

// Restore references from the original namespace, never from a manager whose
// physical components have already been shifted. Shared by preflight and commit.
static void restore_inner_wall_filament_references(
    MixedFilamentManager &mixed_filaments,
    const std::vector<MixedFilament> &old_mixed,
    const std::vector<unsigned int> &filament_id_remap,
    size_t num_filaments, bool merging)
{
    MixedFilamentManager previous_references;
    previous_references.mixed_filaments() = old_mixed;
    previous_references.remap_inner_wall_filaments(filament_id_remap);
    std::unordered_map<uint64_t, const MixedFilament *> previous_rows;
    for (const MixedFilament &previous : previous_references.mixed_filaments())
        if (previous.stable_id != 0)
            previous_rows.emplace(previous.stable_id, &previous);

    for (MixedFilament &row : mixed_filaments.mixed_filaments()) {
        const auto previous = previous_rows.find(row.stable_id);
        if (previous == previous_rows.end())
            continue; // A newly loaded row has no old-layout reference.
        const bool removed_inner_selection = row.has_missing_inner_wall();
        row.inner_wall_filaments = previous->second->inner_wall_filaments;
        if (row.has_missing_inner_wall()) {
            row.enabled = false;
        } else if (merging &&
                   removed_inner_selection && previous->second->enabled &&
                   !row.deleted && !row.has_missing_component()) {
            // Explicit merge follows its replacement. Plain deletion keeps
            // the missing marker; missing outer components stay disabled.
            row.enabled = true;
            if (!row.is_available(num_filaments))
                row.enabled = false;
        }
    }
}

PresetBundle::PresetBundle(FilamentCountTransaction, const PresetBundle &source)
    : project_config(source.project_config)
{
    // The matrix and mixed-colour helpers read only the active printer and
    // process configs. Slot arrays and both managers are staged by the caller.
    printers.get_edited_preset().config = source.printers.get_edited_preset().config;
    prints.get_edited_preset().config = source.prints.get_edited_preset().config;
}

// Apply a physical-filament count change on a detached bundle and publish it only
// after the final N + M + T layout and complete old->new runtime-ID remap have
// both been validated. Count-only changes use positional identity; an explicit
// indexed delete preserves that index (and optional replacement) across every
// physical array. Virtual families are never mistaken for physical IDs.
bool PresetBundle::apply_filament_count_transaction(
    const std::vector<std::string>              &new_filament_presets,
    const std::vector<std::string>              &new_filament_colors,
    const std::vector<std::vector<std::string>> &new_ams_multi_colors,
    size_t deleted_filament_index,
    int    replacement_filament_index)
{
    const size_t old_num_filaments = this->filament_presets.size();
    const size_t new_num_filaments = new_filament_presets.size();
    const bool single_physical_deletion =
        deleted_filament_index != size_t(-1);
    if (new_filament_colors.size() != new_num_filaments ||
        new_ams_multi_colors.size() != new_num_filaments) {
        BOOST_LOG_TRIVIAL(error)
            << "Refusing filament batch transaction with misaligned preset/color arrays";
        return false;
    }
    if (single_physical_deletion &&
        (old_num_filaments != new_num_filaments + 1 ||
         deleted_filament_index >= old_num_filaments)) {
        BOOST_LOG_TRIVIAL(error)
            << "Refusing malformed single-filament deletion transaction";
        return false;
    }
    if (!single_physical_deletion && replacement_filament_index != -1) {
        BOOST_LOG_TRIVIAL(error)
            << "Refusing replacement target outside a single-filament deletion";
        return false;
    }
    if (texture_mapping.read_only_protected()) {
        BOOST_LOG_TRIVIAL(warning)
            << "Protected Texture Mapping data blocks a physical filament count change";
        return false;
    }

    try {
        std::vector<std::string> old_filament_colors;
        if (const ConfigOptionStrings *colors =
                project_config.option<ConfigOptionStrings>("filament_colour"))
            old_filament_colors = colors->values;
        if (old_filament_colors.empty() && old_num_filaments != 0)
            old_filament_colors.assign(old_num_filaments, "#26A69A");
        else if (!old_filament_colors.empty())
            old_filament_colors.resize(old_num_filaments, old_filament_colors.front());

        // Canonicalize stable FullSpectrum identities on a copy. If a bundle has
        // not hydrated its manager yet, the committed project definitions remain
        // the authoritative fallback.
        MixedFilamentManager old_mixed_manager = mixed_filaments;
        if (const ConfigOptionString *definitions =
                project_config.option<ConfigOptionString>("mixed_filament_definitions");
            definitions != nullptr && !definitions->value.empty()) {
            old_mixed_manager.clear_custom_entries();
            old_mixed_manager.load_custom_entries(definitions->value, old_filament_colors);
        }
        const std::string normalized_old_mixed_definitions =
            old_mixed_manager.serialize_custom_entries();
        const std::vector<MixedFilament> old_mixed =
            old_mixed_manager.mixed_filaments();
        const size_t old_mixed_virtual_count = old_mixed_manager.virtual_count();

        // Prefer committed Texture definitions when present, while retaining an
        // already-hydrated manager for legacy callers that have not serialized it.
        TextureMappingManager old_texture_mapping = texture_mapping;
        const ConfigOptionString *texture_definitions =
            project_config.option<ConfigOptionString>("texture_mapping_definitions");
        if (texture_definitions != nullptr && !texture_definitions->value.empty()) {
            const TextureMappingLoadResult load_result = old_texture_mapping.load_definitions(
                texture_definitions->value,
                texture_mapping_id_context(old_num_filaments, old_mixed_manager));
            if (load_result.read_only()) {
                BOOST_LOG_TRIVIAL(warning)
                    << "Protected serialized Texture Mapping data blocks a physical filament count change";
                return false;
            }
        } else if (!old_texture_mapping.rebuild_layout(
                       texture_mapping_id_context(old_num_filaments, old_mixed_manager)) &&
                   old_texture_mapping.layout().state !=
                       TextureMappingLayoutState::ChannelLimitExceeded) {
            BOOST_LOG_TRIVIAL(warning)
                << "Invalid old Texture Mapping layout blocks a physical filament count change";
            return false;
        }

        const TextureMappingLayout old_layout = checked_texture_mapping_layout(
            texture_mapping_id_context(old_num_filaments, old_mixed_manager),
            old_texture_mapping.zone_count());
        if (!old_layout.total_runtime_channels ||
            *old_layout.total_runtime_channels >
                size_t(std::numeric_limits<unsigned int>::max())) {
            BOOST_LOG_TRIVIAL(warning)
                << "Old runtime filament namespace is too large to remap safely";
            return false;
        }

        // Preflight the complete destination namespace before touching either
        // detached manager. Physical deletion preserves virtual slots, so the
        // old M/T counts are the exact destination counts.
        const TextureMappingLayout requested_layout = checked_texture_mapping_layout(
            texture_mapping_id_context(new_num_filaments, old_mixed_manager),
            old_texture_mapping.zone_count());
        if (!requested_layout.executable() ||
            !requested_layout.total_runtime_channels) {
            BOOST_LOG_TRIVIAL(warning)
                << "Runtime filament channel limit blocks physical filament change: physical="
                << new_num_filaments << ", mixed=" << old_mixed_virtual_count
                << ", texture=" << old_texture_mapping.zone_count();
            return false;
        }

        MixedFilamentManager staged_mixed = old_mixed_manager;
        TextureMappingManager staged_texture = old_texture_mapping;
        if (single_physical_deletion) {
            staged_mixed.remove_physical_filament(
                unsigned(deleted_filament_index + 1),
                unsigned(old_num_filaments));
            if (!staged_texture.remap_deleted_physical_filament(
                    unsigned(deleted_filament_index + 1),
                    replacement_filament_index,
                    texture_mapping_id_context(new_num_filaments, staged_mixed))) {
                BOOST_LOG_TRIVIAL(warning)
                    << "Texture component remap failed during physical filament deletion";
                return false;
            }
        } else {
            // A count-only shrink has positional identity and removes the tail.
            // Intermediate layouts may still exceed the channel limit when an
            // over-limit legacy project is being repaired by a larger shrink.
            for (size_t current_count = old_num_filaments;
                 current_count > new_num_filaments; --current_count) {
                staged_mixed.remove_physical_filament(
                    unsigned(current_count), unsigned(current_count));
                const bool texture_remapped =
                    staged_texture.remap_deleted_physical_filament(
                        unsigned(current_count), -1,
                        texture_mapping_id_context(current_count - 1, staged_mixed));
                if (!texture_remapped &&
                    staged_texture.layout().state !=
                        TextureMappingLayoutState::ChannelLimitExceeded) {
                    BOOST_LOG_TRIVIAL(warning)
                        << "Texture component remap failed during physical filament batch shrink";
                    return false;
                }
            }
        }

        // Preflight inner references in the same destination namespace that
        // update_multi_material_filament_presets() will publish. Physical removal
        // already changed A/B and gradient IDs, so recover inner IDs from old_mixed.
        PresetBundle candidate(FilamentCountTransaction{}, *this);
        candidate.mixed_filaments = staged_mixed;
        candidate.build_filament_id_remap(
            old_mixed, old_num_filaments, new_num_filaments,
            single_physical_deletion,
            single_physical_deletion ? unsigned(deleted_filament_index + 1) : 0u,
            single_physical_deletion ? replacement_filament_index : -1);
        restore_inner_wall_filament_references(
            staged_mixed, old_mixed, candidate.m_last_filament_id_remap,
            new_num_filaments, single_physical_deletion && replacement_filament_index >= 0);

        const TextureMappingIdContext staged_context =
            texture_mapping_id_context(new_num_filaments, staged_mixed);
        if (!staged_texture.rebuild_layout(staged_context)) {
            BOOST_LOG_TRIVIAL(warning)
                << "Final Texture Mapping layout is not executable before filament commit";
            return false;
        }
        const TextureMappingLayout staged_layout = checked_texture_mapping_layout(
            staged_context, staged_texture.zone_count());
        if (!staged_layout.executable() || !staged_layout.total_runtime_channels) {
            BOOST_LOG_TRIVIAL(warning)
                << "Final runtime filament layout failed pre-commit validation";
            return false;
        }

        const std::string staged_mixed_definitions =
            staged_mixed.serialize_custom_entries();
        const std::string staged_texture_definitions =
            staged_texture.serialize_definitions();

        candidate.filament_presets = new_filament_presets;
        candidate.ams_multi_color_filment = new_ams_multi_colors;
        // Its original manager is the remap source. For count-only changes,
        // staged definitions below supply the already adjusted outer components.
        candidate.mixed_filaments = old_mixed_manager;
        candidate.texture_mapping = single_physical_deletion ?
            old_texture_mapping : staged_texture;

        candidate.project_config
            .option<ConfigOptionStrings>("filament_colour", true)->values =
                new_filament_colors;
        // Preserve the appearance of every surviving physical slot in the
        // same detached transaction as its preset, color and nozzle mapping.
        for (const char *key : {"filament_multi_colour", "filament_colour_type"}) {
            const bool color_type = std::string(key) == "filament_colour_type";
            std::vector<std::string> &values = candidate.project_config
                .option<ConfigOptionStrings>(key, true)->values;
            if (single_physical_deletion && deleted_filament_index < values.size())
                values.erase(values.begin() + deleted_filament_index);
            values.resize(new_num_filaments, color_type ? "1" : "");
            for (size_t index = old_num_filaments; index < new_num_filaments; ++index)
                values[index] = color_type ? "1" : new_filament_colors[index];
        }
        auto &diameter_map = candidate.project_config.option<ConfigOptionStrings>("filament_diameter_map", true)->values;
        if (single_physical_deletion && deleted_filament_index < diameter_map.size())
            diameter_map.erase(diameter_map.begin() + deleted_filament_index);
        diameter_map.resize(new_num_filaments);
        auto prepare_indexed_option = [single_physical_deletion,
                                       deleted_filament_index,
                                       new_num_filaments](ConfigOptionInts *option,
                                                          int fill) {
            if (single_physical_deletion &&
                deleted_filament_index < option->values.size()) {
                option->values.erase(
                    option->values.begin() + deleted_filament_index);
            }
            option->values.resize(new_num_filaments, fill);
        };
        ConfigOptionInts *candidate_filament_map =
            candidate.project_config.option<ConfigOptionInts>("filament_map", true);
        prepare_indexed_option(candidate_filament_map, 1);
        if (auto *pending = candidate.project_config.option<ConfigOptionBools>("filament_replacement_pending")) {
            if (single_physical_deletion && deleted_filament_index < pending->size())
                pending->values.erase(pending->values.begin() + deleted_filament_index);
            pending->values.resize(new_num_filaments, false);
        }
        prepare_indexed_option(
            candidate.project_config.option<ConfigOptionInts>(
                "filament_volume_map", true),
            0);
        candidate.project_config
            .option<ConfigOptionInts>("filament_map_2", true)->values =
                build_filament_map_2(candidate_filament_map->values);

        // flush_volumes_vector carries two values per physical slot. Normalize
        // its old shape on the detached copy, then remove the same indexed pair
        // as the preset list. update_multi_* handles the square matrix itself.
        if (single_physical_deletion) {
            std::vector<double> &flush_vector = candidate.project_config
                .option<ConfigOptionFloats>("flush_volumes_vector", true)->values;
            while (flush_vector.size() < 2 * old_num_filaments) {
                flush_vector.push_back(flush_vector.size() > 1 ?
                    flush_vector[0] : 140.);
                flush_vector.push_back(flush_vector.size() > 1 ?
                    flush_vector[1] : 140.);
            }
            flush_vector.resize(2 * old_num_filaments);
            const size_t erase_offset = 2 * deleted_filament_index;
            flush_vector.erase(flush_vector.begin() + erase_offset,
                               flush_vector.begin() + erase_offset + 2);
        }

        auto store_definitions = [](DynamicPrintConfig &config,
                                    const char         *key,
                                    const std::string  &value) {
            config.option<ConfigOptionString>(key, true)->value = value;
        };
        const std::string &candidate_mixed_definitions =
            single_physical_deletion ? normalized_old_mixed_definitions :
                                       staged_mixed_definitions;
        const std::string old_texture_definitions =
            old_texture_mapping.serialize_definitions();
        const std::string &candidate_texture_definitions =
            single_physical_deletion ? old_texture_definitions :
                                       staged_texture_definitions;
        store_definitions(candidate.project_config, "mixed_filament_definitions",
                          candidate_mixed_definitions);
        store_definitions(candidate.prints.get_edited_preset().config,
                          "mixed_filament_definitions",
                          candidate_mixed_definitions);
        store_definitions(candidate.project_config, "texture_mapping_definitions",
                          candidate_texture_definitions);
        store_definitions(candidate.prints.get_edited_preset().config,
                          "texture_mapping_definitions",
                          candidate_texture_definitions);

        if (single_physical_deletion) {
            candidate.update_multi_material_filament_presets(
                deleted_filament_index, old_num_filaments,
                replacement_filament_index);
        } else {
            candidate.update_multi_material_filament_presets(
                size_t(-1), old_num_filaments);
        }
        candidate.mixed_filaments.refresh_display_colors(new_filament_colors);

        const TextureMappingIdContext new_texture_context =
            texture_mapping_id_context(new_num_filaments, candidate.mixed_filaments);
        if (!candidate.texture_mapping.rebuild_layout(new_texture_context)) {
            BOOST_LOG_TRIVIAL(warning)
                << "Final Texture Mapping layout is not executable after batch change";
            return false;
        }
        const TextureMappingLayout final_layout = checked_texture_mapping_layout(
            new_texture_context, candidate.texture_mapping.zone_count());
        if (!final_layout.executable() || !final_layout.total_runtime_channels) {
            BOOST_LOG_TRIVIAL(warning)
                << "Final runtime filament layout failed validation after batch change";
            return false;
        }

        const std::string final_mixed_definitions =
            candidate.mixed_filaments.serialize_custom_entries();
        const std::string final_texture_definitions =
            candidate.texture_mapping.serialize_definitions();
        if (final_mixed_definitions != staged_mixed_definitions ||
            final_texture_definitions != staged_texture_definitions) {
            BOOST_LOG_TRIVIAL(error)
                << "Detached filament update diverged from the preflighted manager state";
            return false;
        }
        store_definitions(candidate.project_config, "mixed_filament_definitions",
                          final_mixed_definitions);
        store_definitions(candidate.prints.get_edited_preset().config,
                          "mixed_filament_definitions", final_mixed_definitions);
        store_definitions(candidate.project_config, "texture_mapping_definitions",
                          final_texture_definitions);
        store_definitions(candidate.prints.get_edited_preset().config,
                          "texture_mapping_definitions", final_texture_definitions);

        // Rebuild from the true pre-transaction namespace, not the already
        // tail-adjusted candidate snapshot used internally by update_multi_*.
        candidate.build_filament_id_remap(
            old_mixed, old_num_filaments, new_num_filaments,
            single_physical_deletion,
            single_physical_deletion ?
                unsigned(deleted_filament_index + 1) : 0u,
            single_physical_deletion ? replacement_filament_index : -1);
        const size_t expected_prefix_size =
            old_num_filaments + old_mixed_virtual_count;
        if (candidate.m_last_filament_id_remap.size() != expected_prefix_size) {
            BOOST_LOG_TRIVIAL(error)
                << "Incomplete FullSpectrum runtime-ID remap blocks batch commit";
            return false;
        }
        for (const TextureMappingZone &old_zone : old_texture_mapping.zones()) {
            const std::optional<unsigned int> mapped =
                candidate.texture_mapping.runtime_id_for_stable_id(
                    old_zone.stable_id);
            candidate.m_last_filament_id_remap.push_back(
                mapped.value_or(0));
        }
        if (candidate.m_last_filament_id_remap.size() !=
            *old_layout.total_runtime_channels) {
            BOOST_LOG_TRIVIAL(error)
                << "Incomplete Texture runtime-ID suffix remap blocks batch commit";
            return false;
        }
        for (unsigned int mapped : candidate.m_last_filament_id_remap) {
            if (size_t(mapped) > *final_layout.total_runtime_channels) {
                BOOST_LOG_TRIVIAL(error)
                    << "Out-of-range runtime-ID remap blocks batch commit";
                return false;
            }
        }
        bool identity_remap = true;
        for (size_t index = 0;
             index < candidate.m_last_filament_id_remap.size(); ++index) {
            if (candidate.m_last_filament_id_remap[index] != index + 1) {
                identity_remap = false;
                break;
            }
        }
        // An identity mapping over the old domain still carries information
        // when the runtime namespace grew: downstream consumers must append
        // the new slots to stored print sequences and normalize every config
        // copy. It is redundant only when both domains have the same width.
        if (identity_remap &&
            *old_layout.total_runtime_channels ==
                *final_layout.total_runtime_channels)
            candidate.m_last_filament_id_remap.clear();

        // Preserve DynamicPrintConfig option addresses: the CFS caller keeps a
        // filament_colour pointer across this call. Only swap the values changed
        // by the detached update, then publish both managers and the remap.
        filament_presets = std::move(candidate.filament_presets);
        ams_multi_color_filment =
            std::move(candidate.ams_multi_color_filment);
        project_config.option<ConfigOptionStrings>("filament_colour", true)->values =
            std::move(candidate.project_config
                          .option<ConfigOptionStrings>("filament_colour")->values);
        for (const char *key : {"filament_multi_colour", "filament_colour_type", "filament_diameter_map"}) {
            project_config.option<ConfigOptionStrings>(key, true)->values =
                std::move(candidate.project_config
                              .option<ConfigOptionStrings>(key)->values);
        }
        project_config.apply_only(candidate.project_config, {"filament_replacement_pending"}, true);
        project_config.option<ConfigOptionInts>("filament_map", true)->values =
            std::move(candidate.project_config
                          .option<ConfigOptionInts>("filament_map")->values);
        project_config.option<ConfigOptionInts>("filament_volume_map", true)->values =
            std::move(candidate.project_config
                          .option<ConfigOptionInts>("filament_volume_map")->values);
        project_config.option<ConfigOptionInts>("filament_map_2", true)->values =
            std::move(candidate.project_config
                          .option<ConfigOptionInts>("filament_map_2")->values);
        project_config.option<ConfigOptionFloats>("flush_volumes_vector", true)->values =
            std::move(candidate.project_config
                          .option<ConfigOptionFloats>("flush_volumes_vector")->values);
        project_config.option<ConfigOptionFloats>("flush_volumes_matrix", true)->values =
            std::move(candidate.project_config
                          .option<ConfigOptionFloats>("flush_volumes_matrix")->values);
        project_config.option<ConfigOptionString>(
            "mixed_filament_definitions", true)->value =
                std::move(candidate.project_config.option<ConfigOptionString>(
                    "mixed_filament_definitions")->value);
        project_config.option<ConfigOptionString>(
            "texture_mapping_definitions", true)->value =
                std::move(candidate.project_config.option<ConfigOptionString>(
                    "texture_mapping_definitions")->value);
        prints.get_edited_preset().config.option<ConfigOptionString>(
            "mixed_filament_definitions", true)->value =
                std::move(candidate.prints.get_edited_preset().config
                    .option<ConfigOptionString>(
                        "mixed_filament_definitions")->value);
        prints.get_edited_preset().config.option<ConfigOptionString>(
            "texture_mapping_definitions", true)->value =
                std::move(candidate.prints.get_edited_preset().config
                    .option<ConfigOptionString>(
                        "texture_mapping_definitions")->value);
        mixed_filaments = std::move(candidate.mixed_filaments);
        texture_mapping = std::move(candidate.texture_mapping);
        m_last_filament_id_remap =
            std::move(candidate.m_last_filament_id_remap);
        // Publish append permission with the final N+M+T map. The detached
        // candidate's earlier N+M proof cannot certify a shifted Texture suffix.
        m_last_filament_palette_append = surface_paint_physical_palette_append(
            old_num_filaments, new_num_filaments,
            *old_layout.total_runtime_channels - old_num_filaments,
            *final_layout.total_runtime_channels - new_num_filaments,
            single_physical_deletion, m_last_filament_id_remap);
        if (new_num_filaments != old_num_filaments)
            invalidate_nozzle_mode_selection_snapshots();
        return true;
    } catch (const std::exception &exception) {
        BOOST_LOG_TRIVIAL(error)
            << "Filament batch transaction failed before commit: "
            << exception.what();
        return false;
    }
}

void PresetBundle::initialize_added_filament_nozzles(size_t first_new_slot)
{
    if (first_new_slot >= filament_presets.size() ||
        !has_nozzle_type_parameters(printers.get_edited_preset().config) ||
        !multi_nozzle_diameter_mode_enabled(project_config))
        return;

    std::string preferred_variant;
    if (first_new_slot > 0) {
        try {
            preferred_variant = get_selected_filament_nozzle_variant(first_new_slot - 1).variant_id;
        } catch (const ConfigurationError &error) {
            BOOST_LOG_TRIVIAL(warning) << "Cannot reuse previous filament nozzle: " << error.what();
        }
    }

    for (size_t slot = first_new_slot; slot < filament_presets.size(); ++slot) {
        try {
            if (get_selected_filament_nozzle_variant(slot).nozzle_diameter > 0.0)
                continue;
            const auto available = get_filament_nozzle_variants(slot);
            if (available.empty())
                continue;
            const auto preferred = std::find_if(available.begin(), available.end(), [&](const NozzleVariantInfo &variant) {
                return variant.variant_id == preferred_variant;
            });
            set_filament_nozzle_variant(slot, preferred != available.end() ? *preferred : available.front());
        } catch (const ConfigurationError &error) {
            BOOST_LOG_TRIVIAL(warning) << "Cannot initialize nozzle for added filament " << slot + 1 << ": " << error.what();
        }
    }
}

// BBS
bool PresetBundle::set_num_filaments(unsigned int n, std::string new_color)
{
    const size_t old_filament_count = filament_presets.size();

    std::vector<std::string> new_filament_presets = filament_presets;
    if (size_t(n) > old_filament_count && old_filament_count != 0)
        new_filament_presets.resize(n, new_filament_presets.back());
    else
        new_filament_presets.resize(n);

    std::vector<std::string> new_filament_colors;
    if (const ConfigOptionStrings *filament_color =
            project_config.option<ConfigOptionStrings>("filament_colour"))
        new_filament_colors = filament_color->values;
    if (size_t(n) > new_filament_colors.size()) {
        const std::string fill = new_filament_colors.empty() ?
            std::string("#26A69A") : new_filament_colors.front();
        new_filament_colors.resize(n, fill);
    } else {
        new_filament_colors.resize(n);
    }
    if (!new_color.empty() && old_filament_count < size_t(n)) {
        std::fill(new_filament_colors.begin() + old_filament_count,
                  new_filament_colors.end(), new_color);
    }

    std::vector<std::vector<std::string>> new_ams_multi_colors =
        ams_multi_color_filment;
    new_ams_multi_colors.resize(n);

    return apply_filament_count_transaction(new_filament_presets,
                                            new_filament_colors,
                                            new_ams_multi_colors);
}

bool PresetBundle::update_num_filaments(unsigned int to_del_flament_id,
                                        int replace_filament_id)
{
    const size_t old_filament_count = filament_presets.size();
    if (to_del_flament_id >= old_filament_count) {
        BOOST_LOG_TRIVIAL(error)
            << "Refusing out-of-range physical filament deletion";
        return false;
    }
    if (texture_mapping.read_only_protected()) {
        BOOST_LOG_TRIVIAL(warning)
            << "Protected Texture Mapping data blocks physical filament deletion";
        return false;
    }

    std::vector<std::string> new_filament_presets = filament_presets;
    new_filament_presets.erase(
        new_filament_presets.begin() + to_del_flament_id);
    const size_t new_filament_count = new_filament_presets.size();

    std::vector<std::string> new_filament_colors;
    if (const ConfigOptionStrings *filament_color =
            project_config.option<ConfigOptionStrings>("filament_colour")) {
        new_filament_colors = filament_color->values;
    }
    if (to_del_flament_id < new_filament_colors.size()) {
        new_filament_colors.erase(
            new_filament_colors.begin() + to_del_flament_id);
    }
    const std::string color_fill = new_filament_colors.empty() ?
        std::string("#26A69A") : new_filament_colors.front();
    new_filament_colors.resize(new_filament_count, color_fill);

    std::vector<std::vector<std::string>> new_ams_multi_colors =
        ams_multi_color_filment;
    if (to_del_flament_id < new_ams_multi_colors.size()) {
        new_ams_multi_colors.erase(
            new_ams_multi_colors.begin() + to_del_flament_id);
    }
    new_ams_multi_colors.resize(new_filament_count);

    return apply_filament_count_transaction(
        new_filament_presets, new_filament_colors, new_ams_multi_colors,
        to_del_flament_id, replace_filament_id);
}
unsigned int PresetBundle::sync_ams_list(unsigned int &unknowns)
{
    if (!has_nozzle_type_parameters(printers.get_edited_preset().config))
        return sync_ams_list_impl(unknowns);
    PresetBundle prepared(*this);
    unsigned int prepared_unknowns = unknowns;
    const unsigned int count = prepared.sync_ams_list_impl(prepared_unknowns);
    if (count != 0) {
        prepared.synchronize_nozzle_type_preset_sources_impl(false);
        *this = prepared;
        m_last_filament_id_remap = std::move(prepared.m_last_filament_id_remap);
        m_last_filament_palette_append = prepared.m_last_filament_palette_append;
        unknowns = prepared_unknowns;
    }
    return count;
}

unsigned int PresetBundle::sync_ams_list_impl(unsigned int &unknowns)
{
    const bool typed = has_nozzle_type_parameters(printers.get_edited_preset().config);
    if (texture_mapping.read_only_protected()) {
        BOOST_LOG_TRIVIAL(warning)
            << "Refusing CFS filament sync while Texture Mapping definitions are read-only protected.";
        return 0;
    }

    std::vector<std::string> candidate_filament_presets;
    std::vector<std::string> candidate_filament_colors;
    std::vector<std::vector<std::string>> candidate_multi_colors;
    unsigned int candidate_unknowns = 0;
    for (auto &entry : filament_ams_list) {
        auto &ams = entry.second;
        auto filament_id = ams.opt_string("filament_id", 0u);
        auto filament_color = ams.opt_string("filament_colour", 0u);
        auto filament_changed =
            !ams.has("filament_changed") || ams.opt_bool("filament_changed");
        std::vector<std::string> filament_multi_color;
        if (const ConfigOptionStrings *multi_color =
                ams.opt<ConfigOptionStrings>("filament_multi_colors"))
            filament_multi_color = multi_color->values;
        if (filament_id.empty())
            continue;
        if (!filament_changed &&
            this->filament_presets.size() > candidate_filament_presets.size()) {
            candidate_filament_presets.push_back(
                this->filament_presets[candidate_filament_presets.size()]);
            candidate_filament_colors.push_back(filament_color);
            candidate_multi_colors.push_back(std::move(filament_multi_color));
            continue;
        }
        auto iter = std::find_if(filaments.begin(), filaments.end(), [this, &filament_id, typed](auto &f) {
            return (typed ? has_nozzle_type_parameters(f.config) :
                    f.is_compatible && filaments.get_preset_base(f) == &f) && f.filament_id == filament_id; });
        if (iter == filaments.end() && typed)
            throw ConfigurationError("AMS material recipe not found: " + filament_id);
        if (iter == filaments.end()) {
            BOOST_LOG_TRIVIAL(warning)
                << __FUNCTION__
                << boost::format(": filament_id %1% not found or system or compatible") % filament_id;
            auto filament_type = ams.has("filament_type") ?
                ams.opt_string("filament_type", 0u) : std::string {};
            if (!filament_type.empty()) {
                filament_type = "Generic " + filament_type;
                iter = std::find_if(
                    filaments.begin(), filaments.end(),
                    [&filament_type](auto &filament) {
                        return filament.is_compatible && filament.is_system &&
                               boost::algorithm::starts_with(
                                   filament.name, filament_type);
                    });
            }
            if (iter == filaments.end()) {
                // Prefer the old preset in the same physical slot. Physical
                // identity for CFS sync is positional, never a virtual ID.
                if (candidate_filament_presets.size() <
                    this->filament_presets.size()) {
                    candidate_filament_presets.push_back(
                        this->filament_presets[
                            candidate_filament_presets.size()]);
                    candidate_filament_colors.push_back(filament_color);
                    candidate_multi_colors.push_back(
                        std::move(filament_multi_color));
                    ++candidate_unknowns;
                    continue;
                }
                iter = std::find_if(
                    filaments.begin(), filaments.end(),
                    [](auto &filament) {
                        return filament.is_compatible && filament.is_system;
                    });
                if (iter == filaments.end())
                    continue;
            }
            ++candidate_unknowns;
        }
        candidate_filament_presets.push_back(iter->name);
        candidate_filament_colors.push_back(filament_color);
        candidate_multi_colors.push_back(std::move(filament_multi_color));
    }
    if (candidate_filament_presets.empty())
        return 0;
    if (typed) {
        invalidate_nozzle_mode_selection_snapshots();
        const auto *old_targets = project_config.option<ConfigOptionStrings>("filament_diameter_map");
        std::vector<std::string> targets(candidate_filament_presets.size());
        std::vector<bool> consumed(this->filament_presets.size(), false);
        for (size_t slot = 0; slot < candidate_filament_presets.size(); ++slot) {
            const Preset *selected = filaments.find_preset(candidate_filament_presets[slot], false);
            std::set<std::string> previous_targets;
            for (size_t previous = 0; previous < this->filament_presets.size(); ++previous) {
                const Preset *old = filaments.find_preset(this->filament_presets[previous], false);
                if (selected != nullptr && old != nullptr &&
                    (old->name == selected->name || (!old->filament_id.empty() && old->filament_id == selected->filament_id)))
                    previous_targets.insert(old_targets != nullptr && previous < old_targets->size() ?
                        old_targets->values[previous] : std::string());
            }
            // Material ID does not identify a spool. Without stable tray ownership,
            // reordered duplicate materials with different targets must be chosen again.
            if (previous_targets.size() > 1)
                continue;
            for (size_t previous = 0; previous < this->filament_presets.size(); ++previous) {
                const Preset *old = filaments.find_preset(this->filament_presets[previous], false);
                if (!consumed[previous] && selected != nullptr && old != nullptr &&
                    (old->name == selected->name || (!old->filament_id.empty() && old->filament_id == selected->filament_id))) {
                    consumed[previous] = true;
                    if (old_targets != nullptr && previous < old_targets->size()) targets[slot] = old_targets->values[previous];
                    break;
                }
            }
        }
        project_config.set_key_value("filament_diameter_map", new ConfigOptionStrings(std::move(targets)));
    }

    if (!apply_filament_count_transaction(candidate_filament_presets,
                                          candidate_filament_colors,
                                          candidate_multi_colors))
        return 0;

    unknowns += candidate_unknowns;
    return unsigned(candidate_filament_presets.size());
}

void PresetBundle::set_calibrate_printer(std::string name)
{
    if (name.empty()) {
        calibrate_filaments.clear();
        return;
    }
    if (!name.empty())
        calibrate_printer = printers.find_preset(name);
    const Preset &                printer_preset = calibrate_printer ? *calibrate_printer : printers.get_edited_preset();
    const PresetWithVendorProfile active_printer = printers.get_preset_with_vendor_profile(printer_preset);
    DynamicPrintConfig            config;
    config.set_key_value("printer_preset", new ConfigOptionString(active_printer.preset.name));
    const ConfigOption *opt = active_printer.preset.config.option("nozzle_diameter");
    if (opt) config.set_key_value("num_extruders", new ConfigOptionInt((int) static_cast<const ConfigOptionFloats *>(opt)->values.size()));
    calibrate_filaments.clear();
    for (size_t i = filaments.num_default_presets(); i < filaments.size(); ++i) {
        const Preset &                preset                          = filaments.m_presets[i];
        const PresetWithVendorProfile this_preset_with_vendor_profile = filaments.get_preset_with_vendor_profile(preset);
        bool                          is_compatible                   = is_compatible_with_printer(this_preset_with_vendor_profile, active_printer, &config);
        if (is_compatible) calibrate_filaments.insert(&preset);
    }
}

std::set<std::string> PresetBundle::get_printer_names_by_printer_type_and_nozzle(const std::string &printer_type, std::string nozzle_diameter_str)
{
    std::set<std::string> printer_names;
    if ("0.0" == nozzle_diameter_str || nozzle_diameter_str.empty()) {
        nozzle_diameter_str = "0.4";
    }
    std::ostringstream    stream;

    for (auto printer_it = this->printers.begin(); printer_it != this->printers.end(); printer_it++) {
        if (!printer_it->is_system) continue;

        ConfigOption *      printer_model_opt = printer_it->config.option("printer_model");
        ConfigOptionString *printer_model_str = dynamic_cast<ConfigOptionString *>(printer_model_opt);
        if (!printer_model_str) continue;

        // use printer_model as printer type
        if (printer_model_str->value != printer_type) continue;

        if (printer_it->name.find(nozzle_diameter_str) != std::string::npos) printer_names.insert(printer_it->name);
    }

    //assert(printer_names.size() == 1);

    for (auto& printer_name : printer_names) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << " printer name: " << printer_name;
    }

    return printer_names;
}

bool PresetBundle::check_filament_temp_equation_by_printer_type_and_nozzle_for_mas_tray(
    const std::string &printer_type, std::string& nozzle_diameter_str, std::string &setting_id, std::string &tag_uid, std::string &nozzle_temp_min, std::string &nozzle_temp_max, std::string& preset_setting_id)
{
    bool is_equation = true;

    std::map<std::string, std::vector<Preset const *>> filament_list = filaments.get_filament_presets();
    std::set<std::string> printer_names       = get_printer_names_by_printer_type_and_nozzle(printer_type, nozzle_diameter_str);

    for (const Preset *preset : filament_list.find(setting_id)->second) {
        if (tag_uid == "0" || (tag_uid.size() == 16 && tag_uid.substr(12, 2) == "01")) continue;
        if (preset && !preset->is_user()) continue;
        ConfigOption *       printer_opt  = const_cast<Preset *>(preset)->config.option("compatible_printers");
        ConfigOptionStrings *printer_strs = dynamic_cast<ConfigOptionStrings *>(printer_opt);
        bool                 compared = false;
        for (const std::string &printer_str : printer_strs->values) {
            if (printer_names.find(printer_str) != printer_names.end()) {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << "nozzle temp matching: preset name: " << preset->name << " printer name: " << printer_str;
                // Compare only once
                if (!compared) {
                    compared                        = true;
                    bool          min_temp_equation = false, max_temp_equation = false;
                    int           min_nozzle_temp = std::stoi(nozzle_temp_min);
                    int           max_nozzle_temp = std::stoi(nozzle_temp_max);
                    ConfigOption *opt_min         = const_cast<Preset *>(preset)->config.option("nozzle_temperature_range_low");
                    if (opt_min) {
                        ConfigOptionInts *opt_min_ints = dynamic_cast<ConfigOptionInts *>(opt_min);
                        min_nozzle_temp                = opt_min_ints->get_at(0);
                        if (std::to_string(min_nozzle_temp) == nozzle_temp_min)
                            min_temp_equation = true;
                        else {
                            BOOST_LOG_TRIVIAL(info) << "tray min temp: " << nozzle_temp_min << " preset min temp: " << min_nozzle_temp;
                            nozzle_temp_min = std::to_string(min_nozzle_temp);
                        }
                    }
                    ConfigOption *opt_max = const_cast<Preset *>(preset)->config.option("nozzle_temperature_range_high");
                    if (opt_max) {
                        ConfigOptionInts *opt_max_ints = dynamic_cast<ConfigOptionInts *>(opt_max);
                        max_nozzle_temp                = opt_max_ints->get_at(0);
                        if (std::to_string(max_nozzle_temp) == nozzle_temp_max)
                            max_temp_equation = true;
                        else {
                            BOOST_LOG_TRIVIAL(info) << "tray max temp: " << nozzle_temp_max << " preset min temp: " << max_nozzle_temp;
                            nozzle_temp_max = std::to_string(max_nozzle_temp);
                        }
                    }
                    if (min_temp_equation && max_temp_equation) {
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << "Determine if the temperature has changed: no changed";
                    } else {
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << "Determine if the temperature has changed: has changed";
                        preset_setting_id = preset->setting_id;
                        is_equation = false;
                    }
                } else {
                    assert(false);
                }
            }
        }
    }
    return is_equation;
}

//BBS: check whether this is the only edited filament
bool PresetBundle::is_the_only_edited_filament(unsigned int filament_index)
{
    int n = this->filament_presets.size();
    if (filament_index >= n)
        return false;

    std::string name = this->filament_presets[filament_index];
    Preset& edited_preset = this->filaments.get_edited_preset();
    if (edited_preset.name != name)
        return false;

    int index = 0;
    while (index < n)
    {
        if (index == filament_index) {
            index ++;
            continue;
        }
        std::string filament_preset = this->filament_presets[index];
        if (edited_preset.name == filament_preset)
            return false;
        else
            index ++;
    }
    return true;
}
int PresetBundle::get_printer_extruder_count() const
{
    return std::max(1, int(physical_nozzle_count(printers.get_edited_preset().config)));
}

bool PresetBundle::has_structured_nozzle_variants() const
{
    const DynamicPrintConfig &config = this->printers.get_edited_preset().config;
    const auto *ids          = config.option<ConfigOptionStrings>("nozzle_variant_ids");
    const auto *diameters    = config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const auto *extruder_ids = config.option<ConfigOptionInts>("nozzle_variant_extruder_ids");
    return ids != nullptr && diameters != nullptr && extruder_ids != nullptr && !ids->empty() &&
           ids->size() == diameters->size() && ids->size() == extruder_ids->size();
}

static std::string nozzle_volume_type_name(NozzleVolumeType volume_type)
{
    switch (volume_type) {
    case nvtHighFlow:    return "High Flow";
    case nvtHybrid:      return "Hybrid";
    case nvtTPUHighFlow: return "TPU High Flow";
    case nvtStandard:
    default:             return "Standard";
    }
}

static std::string nozzle_variant_id(double diameter, NozzleVolumeType volume_type)
{
    std::ostringstream stream;
    stream << "diameter:" << std::fixed << std::setprecision(3) << diameter;
    std::string value = stream.str();
    while (!value.empty() && value.back() == '0')
        value.pop_back();
    if (!value.empty() && value.back() == '.')
        value.pop_back();
    return value + ":volume:" + nozzle_volume_type_name(volume_type);
}

std::vector<NozzleVariantInfo> PresetBundle::get_nozzle_variants(size_t physical_extruder_id) const
{
    const Preset &printer = this->printers.get_edited_preset();
    const auto *base_diameters = dynamic_cast<const ConfigOptionVector<double> *>(printer.config.option("nozzle_diameter"));
    if (base_diameters == nullptr || physical_extruder_id >= base_diameters->size())
        return {};

    std::vector<NozzleVariantInfo> result;
    if (has_nozzle_type_parameters(printer.config)) {
        const auto *drives = dynamic_cast<const ConfigOptionVector<int> *>(printer.config.option("extruder_type"));
        if (drives == nullptr || (drives->size() != 1 && drives->size() != base_diameters->size()))
            throw ConfigurationError("Invalid physical nozzle drive types");
        const ExtruderType drive = ExtruderType(drives->get_at(physical_extruder_id));
        const std::string model = printer_model_identity(printer);
        // Installation choices come from the model's shipped presets, never from
        // the mutable installed diameters or from every enum supported by the application.
        std::map<std::pair<double, int>, NozzleVariantInfo> supported;
        for (const Preset &source : printers.get_presets()) {
            if (!source.is_system || source.is_default ||
                !has_nozzle_type_parameters(source.config) ||
                printer_model_identity(source) != model)
                continue;
            const auto *source_diameters = source.config.option<ConfigOptionFloats>("nozzle_diameter");
            const std::string base = nozzle_source_string(source.config, "printer_variant");
            if (source_diameters == nullptr || source_diameters->size() != base_diameters->size() || base.empty())
                continue;
            const double diameter = nozzle_source_diameter(base);
            const auto *capabilities = source.config.option<ConfigOptionStrings>("extruder_variant_list");
            for (int flow = int(nvtStandard); flow <= int(nvtMaxNozzleVolumeType); ++flow) {
                const auto volume_type = NozzleVolumeType(flow);
                if (find_nozzle_type_parameter_row(source.config, NozzleParameterTable::Printer, drive, volume_type) < 0)
                    continue;
                if (capabilities != nullptr && !capabilities->empty()) {
                    if (capabilities->size() != 1 && capabilities->size() != base_diameters->size())
                        throw ConfigurationError("Invalid physical nozzle capability list");
                    std::istringstream values(capabilities->get_at(physical_extruder_id));
                    const std::string wanted = nozzle_parameter_variant_name(drive, volume_type);
                    std::string value;
                    bool permitted = false;
                    while (std::getline(values, value, ',')) {
                        const size_t begin = value.find_first_not_of(" \t");
                        const size_t end = value.find_last_not_of(" \t");
                        if (begin != std::string::npos && value.substr(begin, end - begin + 1) == wanted)
                            permitted = true;
                    }
                    if (!permitted)
                        continue;
                }
                NozzleVariantInfo item;
                item.variant_id = nozzle_variant_id(diameter, volume_type);
                item.nozzle_diameter = diameter;
                item.nozzle_volume_type = volume_type;
                const auto *minimum = source.config.option<ConfigOptionFloats>("min_layer_height");
                const auto *maximum = source.config.option<ConfigOptionFloats>("max_layer_height");
                item.min_layer_height = minimum != nullptr && !minimum->empty() ? minimum->get_at(physical_extruder_id) : 0.;
                item.max_layer_height = maximum != nullptr && !maximum->empty() ? maximum->get_at(physical_extruder_id) : 0.;
                supported.emplace(std::make_pair(diameter, flow), std::move(item));
            }
        }
        const auto *installed_flows = dynamic_cast<const ConfigOptionVector<int> *>(printer.config.option("nozzle_volume_type"));
        if (installed_flows == nullptr)
            installed_flows = dynamic_cast<const ConfigOptionVector<int> *>(printer.config.option("default_nozzle_volume_type"));
        for (auto &entry : supported) {
            NozzleVariantInfo &item = entry.second;
            item.variant_index = int(result.size());
            item.is_default = std::abs(item.nozzle_diameter - base_diameters->values[physical_extruder_id]) < EPSILON &&
                installed_flows != nullptr && !installed_flows->empty() &&
                int(item.nozzle_volume_type) == installed_flows->get_at(physical_extruder_id);
            result.emplace_back(std::move(item));
        }
        return result;
    }
    const auto *ids = printer.config.option<ConfigOptionStrings>("nozzle_variant_ids");
    const auto *diameters = printer.config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const auto *volume_types = printer.config.option<ConfigOptionEnumsGeneric>("nozzle_variant_volume_types");
    const auto *extruder_ids = printer.config.option<ConfigOptionInts>("nozzle_variant_extruder_ids");
    const auto *indices = printer.config.option<ConfigOptionInts>("nozzle_variant_indices");
    const auto *min_layer_heights = printer.config.option<ConfigOptionFloats>("min_layer_height");
    const auto *max_layer_heights = printer.config.option<ConfigOptionFloats>("max_layer_height");
    const bool has_metadata = (ids != nullptr && diameters != nullptr && extruder_ids != nullptr &&
        !ids->empty() && ids->size() == diameters->size() && ids->size() == extruder_ids->size());

    if (has_metadata) {
        const size_t metadata_rows = ids->size();
        int fallback_index = 0;
        for (size_t i = 0; i < metadata_rows; ++i) {
            if (extruder_ids->values[i] != int(physical_extruder_id + 1))
                continue;
            NozzleVariantInfo item;
            item.variant_index = indices != nullptr && indices->size() == ids->size() ? indices->values[i] : fallback_index;
            item.nozzle_diameter = diameters->values[i];
            int volume_type = int(nvtStandard);
            if (volume_types != nullptr && volume_types->size() == metadata_rows)
                volume_type = volume_types->values[volume_types->size() == 1 ? 0 : i];
            else if (const auto *defaults = printer.config.option<ConfigOptionEnumsGeneric>("default_nozzle_volume_type");
                     defaults != nullptr && !defaults->empty())
                volume_type = defaults->get_at(physical_extruder_id);
            if (volume_type < int(nvtStandard) || volume_type > int(nvtMaxNozzleVolumeType))
                volume_type = int(nvtStandard);
            item.nozzle_volume_type = NozzleVolumeType(volume_type);
            item.variant_id = ids != nullptr && ids->size() == metadata_rows ? ids->values[i] :
                nozzle_variant_id(item.nozzle_diameter, item.nozzle_volume_type);
            NozzleVolumeType default_volume_type = nvtStandard;
            if (const auto *defaults = printer.config.option<ConfigOptionEnumsGeneric>("default_nozzle_volume_type");
                defaults != nullptr && !defaults->empty()) {
                const int value = defaults->get_at(physical_extruder_id);
                if (value >= int(nvtStandard) && value <= int(nvtMaxNozzleVolumeType))
                    default_volume_type = NozzleVolumeType(value);
            }
            item.is_default =
                std::abs(item.nozzle_diameter - base_diameters->get_at(physical_extruder_id)) < EPSILON &&
                item.nozzle_volume_type == default_volume_type;
            {
                item.min_layer_height = min_layer_heights != nullptr && min_layer_heights->size() == ids->size()
                    ? min_layer_heights->values[i] : 0.2 * item.nozzle_diameter;
                item.max_layer_height = max_layer_heights != nullptr && max_layer_heights->size() == ids->size()
                    ? max_layer_heights->values[i] : 0.75 * item.nozzle_diameter;
            }
            result.emplace_back(std::move(item));
            ++fallback_index;
        }
    }


    // Compatibility path for existing parameter packages: diameter sibling
    // presets are exposed as variants while the selected preset remains fixed.
    if (result.empty()) {
        const std::string model = printer.config.opt_string("printer_model");
        const std::string vendor = printer.vendor == nullptr ? std::string() : printer.vendor->id;
        std::set<double> candidates;
        candidates.insert(base_diameters->get_at(physical_extruder_id));
        // Legacy system packages still describe one nozzle diameter per sibling
        // preset. User and project presets remain independent after Save As.
        if (printer.is_system || printer.is_default) {
            for (const Preset &candidate : this->printers.get_presets()) {
                if (candidate.is_default || !candidate.is_system ||
                    candidate.config.opt_string("printer_model") != model)
                    continue;
                const std::string candidate_vendor = candidate.vendor == nullptr ? std::string() : candidate.vendor->id;
                if (candidate_vendor != vendor)
                    continue;
                const auto *candidate_diameters = dynamic_cast<const ConfigOptionVector<double> *>(candidate.config.option("nozzle_diameter"));
                if (candidate_diameters == nullptr || candidate_diameters->size() != base_diameters->size())
                    continue;
                candidates.insert(candidate_diameters->get_at(physical_extruder_id));
            }
        }

        std::vector<double> ordered(candidates.begin(), candidates.end());
        const auto default_it = std::find_if(ordered.begin(), ordered.end(), [](double diameter) {
            return std::abs(diameter - 0.4) < EPSILON;
        });
        if (default_it != ordered.end())
            std::rotate(ordered.begin(), default_it, default_it + 1);
        NozzleVolumeType default_volume_type = nvtStandard;
        if (const auto *defaults = printer.config.option<ConfigOptionEnumsGeneric>("default_nozzle_volume_type");
            defaults != nullptr && !defaults->empty()) {
            const int value = defaults->get_at(physical_extruder_id);
            if (value >= int(nvtStandard) && value <= int(nvtMaxNozzleVolumeType))
                default_volume_type = NozzleVolumeType(value);
        }
        for (size_t i = 0; i < ordered.size(); ++i) {
            result.push_back({int(i), nozzle_variant_id(ordered[i], default_volume_type), ordered[i],
                              default_volume_type,
                              std::abs(ordered[i] - 0.4) < EPSILON && default_volume_type == nvtStandard});
            NozzleVariantInfo &item = result.back();
            const bool active_diameter = std::abs(item.nozzle_diameter - base_diameters->get_at(physical_extruder_id)) < EPSILON;
            item.min_layer_height = active_diameter && min_layer_heights != nullptr && !min_layer_heights->empty()
                ? min_layer_heights->get_at(physical_extruder_id) : 0.2 * item.nozzle_diameter;
            item.max_layer_height = active_diameter && max_layer_heights != nullptr && !max_layer_heights->empty()
                ? max_layer_heights->get_at(physical_extruder_id) : 0.75 * item.nozzle_diameter;
        }
    }

    if (!result.empty() && std::none_of(result.begin(), result.end(), [](const NozzleVariantInfo &item) { return item.is_default; }))
        result.front().is_default = true;
    return result;
}

bool PresetBundle::set_physical_nozzle_variants(const std::vector<NozzleVariantInfo> &variants)
{
    NozzleTransactionGuard guard(*this);
    if (!stage_physical_nozzle_variants(variants))
        return false;
    complete_installed_nozzle_type_rows();

    // Moving a nozzle changes its physical ID, not the material's selected
    // diameter or flow. Keep pending import choices intact until confirmation.
    const auto &printer = printers.get_edited_preset().config;
    if (!m_project_filament_mapping_pending && is_multi_diameter_execution_candidate(printer, project_config) &&
        supports_filament_nozzle_constraints(printer)) {
        auto &mapping = project_config.option<ConfigOptionInts>("filament_map", true)->values;
        const auto previous = mapping;
        mapping = filament_compatibility_matrix().remap_compatible_nozzles(previous,
            get_print_preset_nozzle_compatibility(prints.get_edited_preset(), true),
            get_print_preset_nozzle_compatibility(prints.get_edited_preset()));
        if (mapping != previous) {
            project_config.option<ConfigOptionInts>("filament_map_2", true)->values = build_filament_map_2(mapping);
            auto runtime = full_config();
            refresh_remapped_flush_volumes(*this, runtime, previous);
        }
    }
    guard.commit();
    return true;
}

bool PresetBundle::stage_physical_nozzle_variants(const std::vector<NozzleVariantInfo> &variants)
{
    const DynamicPrintConfig &physical = printers.get_edited_preset().config;
    if (!has_nozzle_type_parameters(physical))
        throw ConfigurationError("Physical nozzle settings require type-based presets");
    const auto *diameters = physical.option<ConfigOptionFloats>("nozzle_diameter");
    if (diameters == nullptr || variants.size() != diameters->size())
        throw ConfigurationError("Physical nozzle settings must contain every nozzle position");
    std::vector<double> chosen_diameters;
    std::vector<int> chosen_flows;
    std::vector<double> chosen_minimums;
    std::vector<double> chosen_maximums;
    const auto *minimums = physical.option<ConfigOptionFloats>("min_layer_height");
    const auto *maximums = physical.option<ConfigOptionFloats>("max_layer_height");
    bool changed = false;
    bool flow_changed = false;
    for (size_t physical_id = 0; physical_id < variants.size(); ++physical_id) {
        const NozzleVariantInfo &target = variants[physical_id];
        const NozzleVariantInfo installed = get_selected_nozzle_variant(physical_id);
        const bool different = std::abs(target.nozzle_diameter - installed.nozzle_diameter) >= EPSILON ||
            target.nozzle_volume_type != installed.nozzle_volume_type;
        double minimum = minimums != nullptr && !minimums->empty() ? minimums->get_at(physical_id) : 0.;
        double maximum = maximums != nullptr && !maximums->empty() ? maximums->get_at(physical_id) : 0.;
        if (different) {
            const auto available = get_nozzle_variants(physical_id);
            const auto supported = std::find_if(available.begin(), available.end(), [&target](const NozzleVariantInfo &candidate) {
                return std::abs(candidate.nozzle_diameter - target.nozzle_diameter) < EPSILON &&
                    candidate.nozzle_volume_type == target.nozzle_volume_type;
            });
            if (supported == available.end())
                throw ConfigurationError("The selected nozzle specification is not supported at position " +
                                         std::to_string(physical_id + 1));
            // A changed installation receives its authored hardware limits. Preserve
            // every untouched position, including user-adjusted limits.
            minimum = supported->min_layer_height;
            maximum = supported->max_layer_height;
        }
        chosen_diameters.push_back(target.nozzle_diameter);
        chosen_flows.push_back(int(target.nozzle_volume_type));
        chosen_minimums.push_back(minimum);
        chosen_maximums.push_back(maximum);
        changed |= different;
        flow_changed |= target.nozzle_volume_type != installed.nozzle_volume_type;
    }
    if (!changed)
        return false;
    DynamicPrintConfig &updated = printers.get_edited_preset().config;
    updated.option<ConfigOptionFloats>("nozzle_diameter", true)->values = std::move(chosen_diameters);
    updated.option<ConfigOptionFloats>("min_layer_height", true)->values = std::move(chosen_minimums);
    updated.option<ConfigOptionFloats>("max_layer_height", true)->values = std::move(chosen_maximums);
    // Keep an unchanged scalar/default flow representation to avoid a false dirty marker.
    if (flow_changed)
        updated.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values = std::move(chosen_flows);
    printers.update_dirty();
    return true;
}

void PresetBundle::complete_installed_nozzle_type_rows()
{
    Preset &printer = printers.get_edited_preset();
    Preset &process = prints.get_edited_preset();
    try {
        append_system_nozzle_rows(*this, printer, printer.config, NozzleParameterTable::Printer);
        append_system_nozzle_rows(*this, process, process.config, NozzleParameterTable::Process);
        // Machine and process parameters must cover every installed nozzle. Materials may still be unassigned.
        validate_installed_nozzle_type_rows(printer.config, process.config);
    } catch (const ConfigurationError &error) {
        throw ConfigurationError(format(_u8L("Cannot apply the nozzle settings with printer preset %1% and process preset %2%. Choose compatible presets or update the system profiles.\n\n%3%"),
                                        printer.name, process.name, error.what()));
    }
    printers.update_dirty();
    prints.update_dirty();
}

static bool is_k3_or_f039_model(const DynamicPrintConfig &config)
{
    const auto *model = config.option<ConfigOptionString>("printer_model");
    return model && (model->value == "Creality K3" || model->value == "Creality F039");
}

static NozzleVariantInfo installed_type_nozzle(const DynamicPrintConfig &physical, size_t physical_extruder_id, bool multi)
{
    const auto *diameters = physical.option<ConfigOptionFloats>("nozzle_diameter");
    if (diameters == nullptr || physical_extruder_id >= diameters->size())
        throw ConfigurationError("Unknown physical nozzle");
    const auto *flows = dynamic_cast<const ConfigOptionVector<int> *>(physical.option("nozzle_volume_type"));
    if (flows == nullptr)
        flows = dynamic_cast<const ConfigOptionVector<int> *>(physical.option("default_nozzle_volume_type"));
    if (flows == nullptr || (flows->size() != 1 && flows->size() != diameters->size()))
        throw ConfigurationError("Invalid physical nozzle flow types");
    NozzleVariantInfo selected;
    selected.nozzle_diameter = diameters->values[physical_extruder_id];
    selected.nozzle_volume_type = NozzleVolumeType(flows->values[flows->size() == 1 ? 0 : physical_extruder_id]);
    const auto *drives = dynamic_cast<const ConfigOptionVector<int> *>(physical.option("extruder_type"));
    if (drives == nullptr || (drives->size() != 1 && drives->size() != diameters->size()))
        throw ConfigurationError("Invalid physical nozzle drive types");
    const auto height_limit = [&physical, physical_extruder_id](const char *key) {
        const auto *values = physical.option<ConfigOptionFloats>(key);
        return values == nullptr || values->empty() ? 0. : values->get_at(physical_extruder_id);
    };
    selected.min_layer_height = height_limit("min_layer_height");
    selected.max_layer_height = height_limit("max_layer_height");
    if (multi) {
        selected.min_layer_height = multi_nozzle_min_layer_height(selected.nozzle_diameter, selected.min_layer_height);
        selected.max_layer_height = multi_nozzle_max_layer_height(selected.nozzle_diameter, selected.max_layer_height);
    }
    selected.is_default = true;
    return selected;
}

bool PresetBundle::restore_nozzles_for_new_project(const PrinterSelection &previous, AppConfig &config)
{
    if (previous.installed_nozzles.empty())
        return false;
    const auto target = printer_selection();
    if (!target.type_parameters || previous.model != target.model || previous.technology != target.technology ||
        (!previous.embedded && previous.preset_name != target.preset_name))
        return false;

    try {
        const Preset &printer = printers.get_selected_preset();
        const auto &edited = printers.get_edited_preset().config;
        const auto current_diameter = nozzle_source_string(edited, "printer_variant");
        auto diameter = previous.diameter;
        bool multi = nozzle_preset_capabilities(edited).restore_multi(previous.multi_diameter);
        auto hardware = previous.installed_nozzles;
        if (previous.project_installation) {
            // An imported installation can still be in the edited preset after reset.
            const auto section = nozzle_installation_section(printer);
            const Preset *saved = nozzle_history_source(*this, printer, config.get(section, "printer_preset"));
            std::string slots;
            if (saved && !config.get(section, "slots", slots))
                slots = config.get_printer_setting(printer.name, "selected_nozzle_variant_ids");
            hardware = resolve_nozzle_installation(slots);

            // A mode-only choice has no slots. An invalid record falls back as a whole.
            const bool use_history = saved && (slots.empty() || !hardware.empty());
            const Preset &source = use_history ? *saved : printer;
            if (hardware.empty()) {
                for (int i = 0; i < get_printer_extruder_count(); ++i)
                    hardware.push_back(installed_type_nozzle(source.config, size_t(i), false));
            }
            diameter = nozzle_source_string(source.config, "printer_variant");
            multi = nozzle_preset_capabilities(source.config).restore_multi(use_history && config.get(section, "multi_diameter") == "true");
        }

        if (multi != multi_nozzle_diameter_mode_enabled(project_config) || diameter != current_diameter)
            return set_nozzle_diameter_mode(multi, diameter, {}, &hardware, &config);
        // Most new projects keep their active printer. Leave the editors untouched in that case.
        if (hardware.size() != size_t(get_printer_extruder_count()))
            return false;
        for (size_t i = 0; i < hardware.size(); ++i) {
            const auto installed = installed_type_nozzle(edited, i, multi);
            if (std::abs(installed.nozzle_diameter - hardware[i].nozzle_diameter) >= EPSILON ||
                installed.nozzle_volume_type != hardware[i].nozzle_volume_type)
                return set_physical_nozzle_variants(hardware);
        }
        return false;
    } catch (const ConfigurationError &error) {
        BOOST_LOG_TRIVIAL(warning) << "Cannot restore new project nozzles for " << target.preset_name << ": " << error.what();
        return false;
    }
}

NozzleVariantInfo PresetBundle::get_selected_nozzle_variant(size_t physical_extruder_id) const
{
    const DynamicPrintConfig &physical = printers.get_edited_preset().config;
    if (has_nozzle_type_parameters(physical)) {
        NozzleVariantInfo selected = installed_type_nozzle(physical, physical_extruder_id,
            multi_nozzle_diameter_mode_enabled(project_config));
        selected.variant_index = -1;
        selected.variant_id = nozzle_variant_id(selected.nozzle_diameter, selected.nozzle_volume_type);
        const auto available = get_nozzle_variants(physical_extruder_id);
        const auto matching = std::find_if(available.begin(), available.end(), [&selected](const NozzleVariantInfo &item) {
            return std::abs(item.nozzle_diameter - selected.nozzle_diameter) < EPSILON &&
                item.nozzle_volume_type == selected.nozzle_volume_type;
        });
        if (matching != available.end())
            selected.variant_index = matching->variant_index;
        return selected;
    }

    std::vector<NozzleVariantInfo> variants = this->get_nozzle_variants(physical_extruder_id);
    if (variants.empty())
        return NozzleVariantInfo{};

    const size_t extruder_count = size_t(std::max(1, this->get_printer_extruder_count()));
    const auto &printer_config = this->printers.get_edited_preset().config;
    const auto *base_diameters = dynamic_cast<const ConfigOptionVector<double> *>(printer_config.option("nozzle_diameter"));
    auto active_preset_variant = variants.end();
    if (base_diameters != nullptr && physical_extruder_id < base_diameters->size()) {
        const double active_diameter = base_diameters->get_at(physical_extruder_id);
        active_preset_variant = std::find_if(variants.begin(), variants.end(),
            [active_diameter](const NozzleVariantInfo &item) {
                return std::abs(item.nozzle_diameter - active_diameter) < EPSILON;
            });
    }
    if (extruder_count == 1 && !this->has_structured_nozzle_variants() && active_preset_variant != variants.end())
        return *active_preset_variant;

    const auto *selected_ids = this->project_config.option<ConfigOptionStrings>("variant_id");
    if (selected_ids != nullptr && selected_ids->values.size() == extruder_count &&
        !selected_ids->values[physical_extruder_id].empty()) {
        const std::string &selected_id = selected_ids->values[physical_extruder_id];
        const auto it = std::find_if(variants.begin(), variants.end(), [&selected_id](const NozzleVariantInfo &item) {
            return item.variant_id == selected_id;
        });
        if (it != variants.end())
            return *it;
    }

    const auto *selected_indices = this->project_config.option<ConfigOptionInts>("variant_index");
    if (selected_indices != nullptr && selected_indices->values.size() == extruder_count) {
        const int selected_index = selected_indices->values[physical_extruder_id];
        const auto it = std::find_if(variants.begin(), variants.end(), [selected_index](const NozzleVariantInfo &item) {
            return item.variant_index == selected_index;
        });
        if (it != variants.end())
            return *it;
    }

    if (active_preset_variant != variants.end())
        return *active_preset_variant;
    const auto default_it = std::find_if(variants.begin(), variants.end(), [](const NozzleVariantInfo &item) { return item.is_default; });
    return default_it == variants.end() ? variants.front() : *default_it;
}

NozzleVariantInfo PresetBundle::get_selected_filament_nozzle_variant(size_t filament) const
{
    NozzleVariantInfo selected;
    selected.nozzle_diameter = 0.0; // An unset target is not an implicit 0.4 selection.
    const DynamicPrintConfig &printer = printers.get_edited_preset().config;
    if (filament >= filament_presets.size() || !has_nozzle_type_parameters(printer))
        return selected;
    const bool multi = multi_nozzle_diameter_mode_enabled(project_config);
    const auto *targets = project_config.option<ConfigOptionStrings>("filament_diameter_map");
    const std::string diameter = !multi ? nozzle_source_string(printer, "printer_variant") :
        targets != nullptr && filament < targets->size() ? targets->values[filament] : std::string();
    if (!diameter.empty())
        selected.nozzle_diameter = nozzle_source_diameter(diameter);
    const auto *flows = project_config.option<ConfigOptionInts>("filament_volume_map");
    const int flow = flows != nullptr && filament < flows->size() ? flows->values[filament] : int(nvtStandard);
    if (flow < int(nvtStandard) || flow > int(nvtMaxNozzleVolumeType))
        throw ConfigurationError("Invalid selected filament nozzle flow type");
    selected.nozzle_volume_type = NozzleVolumeType(flow);
    if (!multi) {
        const auto *mapping = project_config.option<ConfigOptionInts>("filament_map");
        const auto *installed = printer.option<ConfigOptionFloats>("nozzle_diameter");
        if (mapping != nullptr && installed != nullptr && filament < mapping->size() &&
            mapping->values[filament] > 0 && size_t(mapping->values[filament]) <= installed->size())
            selected.nozzle_volume_type = get_selected_nozzle_variant(size_t(mapping->values[filament] - 1)).nozzle_volume_type;
    }
    if (selected.nozzle_diameter > 0.0)
        selected.variant_id = nozzle_variant_id(selected.nozzle_diameter, selected.nozzle_volume_type);
    return selected;
}

bool PresetBundle::is_filament_compatible_with_single_diameter(const Preset &preset) const
{
    const auto &printer = printers.get_edited_preset().config;
    if (multi_nozzle_diameter_mode_enabled(project_config) || !has_nozzle_type_parameters(printer) ||
        !supports_filament_nozzle_constraints(printer))
        return true;

    try {
        const double diameter = nozzle_source_diameter(nozzle_source_string(printer, "printer_variant"));
        const FilamentRecipeView view(*this, preset);
        const auto &config = view.get();
        const size_t count = physical_nozzle_count(printer);
        const auto rule = parse_filament_rule(config, count);
        const auto *drives = dynamic_cast<const ConfigOptionVector<int> *>(printer.option("extruder_type"));
        if (!rule.valid() || !drives || (drives->size() != 1 && drives->size() != count))
            return false;

        // A standard and a TPU high-flow nozzle can share a diameter. The same
        // physical position must satisfy both the material rule and the type row.
        for (size_t i = 0; i < count; ++i) {
            const auto nozzle = installed_type_nozzle(printer, i, false);
            if (std::abs(nozzle.nozzle_diameter - diameter) >= EPSILON)
                continue;
            const PhysicalNozzleSpec spec{PhysicalNozzleIndex(i), nozzle.nozzle_diameter, int(nozzle.nozzle_volume_type)};
            if (evaluate_filament_nozzle(RealFilamentId(0), rule, spec).can_use() &&
                find_nozzle_type_parameter_row(config, NozzleParameterTable::Filament,
                    ExtruderType(drives->get_at(i)), nozzle.nozzle_volume_type) >= 0)
                return true;
        }
    } catch (const ConfigurationError &) {
        // An invalid spare preset must not prevent opening the rest of the list.
        return false;
    }
    return false;
}

std::vector<FilamentNozzleVariantChoice> PresetBundle::get_filament_nozzle_variant_choices(size_t filament) const
{
    const DynamicPrintConfig &printer = printers.get_edited_preset().config;
    if (filament >= filament_presets.size())
        throw ConfigurationError("Unknown filament slot");
    if (!has_nozzle_type_parameters(printer)) return {};
    const Preset *source = filaments.find_preset(filament_presets[filament], false);
    if (source == nullptr)
        throw ConfigurationError("Filament preset not found: " + filament_presets[filament]);
    const FilamentRecipeView source_view(*this, *source);
    const DynamicPrintConfig &source_config = source_view.get();
    if (!has_nozzle_type_parameters(source_config))
        throw ConfigurationError("Material recipe does not use type-based parameters: " + source->name);
    validate_nozzle_type_parameter_table(source_config, NozzleParameterTable::Filament);
    const auto *diameters = printer.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *drives = dynamic_cast<const ConfigOptionVector<int> *>(printer.option("extruder_type"));
    if (diameters == nullptr || diameters->empty() || drives == nullptr ||
        (drives->size() != 1 && drives->size() != diameters->size()))
        throw ConfigurationError("Invalid physical nozzle diameter or drive declaration");
    const bool multi = multi_nozzle_diameter_mode_enabled(project_config);
    const double unified = multi ? 0.0 : nozzle_source_diameter(nozzle_source_string(printer, "printer_variant"));
    struct CachedDiameterRecipe {
        bool missing = false;
        bool has_error = false;
        std::string error;
        DynamicPrintConfig selected;
        std::optional<ParsedFilamentRule> rule;
    };
    std::map<std::string, CachedDiameterRecipe> recipe_cache;
    auto resolve_diameter_recipe = [&](const std::string &diameter_text) -> const CachedDiameterRecipe & {
        auto [it, inserted] = recipe_cache.emplace(diameter_text, CachedDiameterRecipe{});
        if (!inserted)
            return it->second;
        try {
            const Preset *recipe = find_nozzle_type_filament_recipe_if_available(*source, diameter_text);
            if (recipe == nullptr) {
                it->second.missing = true;
            } else {
                it->second.selected = nozzle_source_material_recipe(FilamentRecipeView(*this, *recipe).get(),
                    source_config, recipe->name, source->name);
                it->second.rule = parse_filament_rule(it->second.selected, diameters->size());
                if (!it->second.rule->valid()) {
                    it->second.has_error = true;
                    it->second.error = it->second.rule->error()->reason == FilamentCompatibilityReason::InvalidPhysicalNozzleCount
                        ? filament_compatibility_nozzle_count_error() : _u8L("Invalid filament compatibility configuration.");
                }
            }
        } catch (const ConfigurationError &error) {
            it->second.has_error = true;
            it->second.error = error.what();
        }
        return it->second;
    };
    std::map<std::pair<double, int>, FilamentNozzleVariantChoice> choices;
    for (size_t physical = 0; physical < diameters->size(); ++physical) {
        const std::vector<NozzleVariantInfo> supported = get_nozzle_variants(physical);
        if (supported.empty())
            throw ConfigurationError("Missing nozzle capability declaration for position " + std::to_string(physical + 1));
        std::optional<NozzleVariantInfo> installed;
        std::string installation_error;
        try {
            installed = installed_type_nozzle(printer, physical, multi);
        } catch (const ConfigurationError &error) {
            // Still show the model's capabilities, but retain the installation error.
            installation_error = error.what();
        }
        for (const NozzleVariantInfo &variant : supported) {
            if (!multi && std::abs(variant.nozzle_diameter - unified) >= EPSILON)
                continue;
            FilamentNozzleVariantChoice choice{variant, FilamentNozzleAvailability::InvalidConfiguration};
            try {
                const CachedDiameterRecipe &cached = resolve_diameter_recipe(nozzle_source_diameter_text(variant.nozzle_diameter));
                if (cached.has_error) {
                    choice.availability = FilamentNozzleAvailability::InvalidConfiguration;
                    choice.diagnostic = cached.error;
                } else if (cached.missing) {
                    // Check the recipe even without an installed nozzle: TPU 0.2 is unsupported,
                    // not a specification that becomes usable just by changing the hardware.
                    choice.availability = FilamentNozzleAvailability::FilamentNotSupported;
                } else if (find_nozzle_type_parameter_row(cached.selected, NozzleParameterTable::Filament,
                        ExtruderType(drives->get_at(physical)), variant.nozzle_volume_type) < 0) {
                    choice.availability = FilamentNozzleAvailability::FilamentNotSupported;
                } else {
                    const auto result = evaluate_filament_nozzle(RealFilamentId(filament), *cached.rule,
                        {PhysicalNozzleIndex(physical), variant.nozzle_diameter, int(variant.nozzle_volume_type)});
                    if (result.can_use()) {
                        if (installed.has_value()) {
                            const bool matches = std::abs(variant.nozzle_diameter - installed->nozzle_diameter) < EPSILON &&
                                variant.nozzle_volume_type == installed->nozzle_volume_type;
                            choice.availability = matches ? FilamentNozzleAvailability::Available :
                                FilamentNozzleAvailability::NozzleNotInstalled;
                        } else {
                            choice.diagnostic = installation_error;
                        }
                    } else if (result.status == FilamentCompatibilityStatus::Forbidden) {
                        choice.availability = FilamentNozzleAvailability::FilamentNotSupported;
                    } else {
                        choice.diagnostic = "Invalid material nozzle restrictions";
                    }
                }
            } catch (const ConfigurationError &error) {
                // Configuration errors remain distinct from an unsupported specification.
                choice.availability = FilamentNozzleAvailability::InvalidConfiguration;
                choice.diagnostic = error.what();
            }
            const auto key = std::make_pair(variant.nozzle_diameter, int(variant.nozzle_volume_type));
            auto insertion = choices.emplace(key, choice);
            // Prefer a usable position, then one that could use this specification after
            // a hardware change. Never combine installation and support from different drives.
            if (!insertion.second && int(choice.availability) < int(insertion.first->second.availability))
                insertion.first->second = std::move(choice);
        }
    }
    const NozzleVariantInfo selected = get_selected_filament_nozzle_variant(filament);
    std::vector<FilamentNozzleVariantChoice> result;
    result.reserve(choices.size());
    for (auto &entry : choices) {
        FilamentNozzleVariantChoice &choice = entry.second;
        choice.variant.variant_index = int(result.size());
        choice.variant.is_default = choice.availability == FilamentNozzleAvailability::Available &&
            std::abs(choice.variant.nozzle_diameter - selected.nozzle_diameter) < EPSILON &&
            choice.variant.nozzle_volume_type == selected.nozzle_volume_type;
        result.push_back(std::move(choice));
    }
    return result;
}

std::vector<NozzleVariantInfo> PresetBundle::get_filament_nozzle_variants(size_t filament) const
{
    std::vector<NozzleVariantInfo> result;
    for (const FilamentNozzleVariantChoice &choice : get_filament_nozzle_variant_choices(filament)) {
        if (choice.availability != FilamentNozzleAvailability::Available)
            continue;
        NozzleVariantInfo variant = choice.variant;
        variant.variant_index = int(result.size());
        result.push_back(std::move(variant));
    }
    return result;
}

const Preset& PresetBundle::resolve_device_filament_recipe(const std::string& preset_name, size_t physical_nozzle,
                                                          const NozzleVariantInfo& reported) const
{
    const Preset* source = filaments.find_preset(preset_name, false);
    if (source == nullptr)
        throw ConfigurationError("Filament preset not found: " + preset_name);
    const auto supported = get_nozzle_variants(physical_nozzle);
    if (std::none_of(supported.begin(), supported.end(), [&reported](const NozzleVariantInfo& candidate) {
            return std::abs(candidate.nozzle_diameter - reported.nozzle_diameter) < EPSILON &&
                candidate.nozzle_volume_type == reported.nozzle_volume_type;
        }))
        throw ConfigurationError("The reported nozzle specification is not supported at this position");
    const auto& printer = printers.get_edited_preset().config;
    const Preset& recipe = find_nozzle_type_filament_recipe(*source, nozzle_source_diameter_text(reported.nozzle_diameter));
    const auto selected = nozzle_source_material_recipe(FilamentRecipeView(*this, recipe).get(),
        nozzle_type_filament_config(*source), recipe.name, source->name);
    const auto* drives = dynamic_cast<const ConfigOptionVector<int>*>(printer.option("extruder_type"));
    if (drives == nullptr || drives->empty() || (drives->size() != 1 && physical_nozzle >= drives->size()))
        throw ConfigurationError("Invalid physical nozzle drive declaration");
    if (find_nozzle_type_parameter_row(selected, NozzleParameterTable::Filament,
            ExtruderType(drives->get_at(physical_nozzle)), reported.nozzle_volume_type) < 0)
        throw ConfigurationError("This filament is not compatible with the selected nozzle");
    const auto rule = parse_filament_rule(selected, physical_nozzle_count(printer));
    const auto result = evaluate_filament_nozzle(RealFilamentId(0), rule,
        {PhysicalNozzleIndex(physical_nozzle), reported.nozzle_diameter, int(reported.nozzle_volume_type)});
    if (result.status == FilamentCompatibilityStatus::InvalidConfiguration)
        throw ConfigurationError("Invalid material nozzle restrictions");
    if (!result.can_use())
        throw ConfigurationError("This filament is not compatible with the selected nozzle");
    return recipe;
}

bool PresetBundle::select_device_filament(size_t filament, const std::string& preset_name, const std::string& color,
                                         const NozzleVariantInfo* variant, int physical_nozzle, DynamicPrintConfig* runtime_config)
{
    if (filament >= filament_presets.size())
        throw ConfigurationError("Unknown filament slot");
    PresetBundle prepared(*this);
    bool hardware_changed = false;
    // Set the target before source synchronization, so a 0.4 CFS choice is never
    // resolved using the slot's old 0.2 recipe.
    if (variant != nullptr && has_nozzle_type_parameters(prepared.printers.get_edited_preset().config)) {
        if (physical_nozzle >= 0 && multi_nozzle_diameter_mode_enabled(prepared.project_config)) {
            const auto installed = prepared.get_selected_nozzle_variant(size_t(physical_nozzle));
            if (std::abs(installed.nozzle_diameter - variant->nozzle_diameter) >= EPSILON ||
                installed.nozzle_volume_type != variant->nozzle_volume_type) {
                std::vector<NozzleVariantInfo> hardware;
                for (int position = 0; position < prepared.get_printer_extruder_count(); ++position)
                    hardware.push_back(position == physical_nozzle ? *variant : prepared.get_selected_nozzle_variant(size_t(position)));
                hardware_changed = prepared.set_physical_nozzle_variants(hardware);
            }
        }
        prepared.invalidate_nozzle_mode_selection_snapshots();
        auto* targets = prepared.project_config.option<ConfigOptionStrings>("filament_diameter_map", true);
        targets->values.resize(filament_presets.size());
        targets->values[filament] = nozzle_source_diameter_text(variant->nozzle_diameter);
        auto* flows = prepared.project_config.option<ConfigOptionInts>("filament_volume_map", true);
        flows->values.resize(filament_presets.size(), int(nvtStandard));
        flows->values[filament] = int(variant->nozzle_volume_type);
    }
    // One staging bundle owns the entire transaction; internal steps must not clone it again.
    prepared.set_filament_preset_impl(filament, preset_name);
    if (has_nozzle_type_parameters(prepared.printers.get_edited_preset().config)) {
        prepared.synchronize_nozzle_type_preset_sources_impl(false);
        prepared.synchronize_nozzle_type_filament_mapping();
    }
    if (variant != nullptr)
        prepared.set_filament_nozzle_variant_impl(filament, *variant);
    if (physical_nozzle >= 0 && has_nozzle_type_parameters(prepared.printers.get_edited_preset().config)) {
        const auto matrix = prepared.filament_compatibility_matrix();
        const auto* result = matrix.result(filament, size_t(physical_nozzle));
        if (result == nullptr || !result->can_use() || (variant != nullptr &&
            (std::abs(result->nozzle.diameter - variant->nozzle_diameter) >= EPSILON ||
             result->nozzle.volume_type != int(variant->nozzle_volume_type))))
            throw ConfigurationError("This filament is not compatible with the selected nozzle");
        prepared.project_config.option<ConfigOptionInts>("filament_map", true)->values[filament] = physical_nozzle + 1;
        prepared.project_config.option<ConfigOptionInts>("filament_map_2", true)->values =
            build_filament_map_2(prepared.project_config.option<ConfigOptionInts>("filament_map")->values);
        // An explicit CFS source must survive automatic regrouping, including
        // machines with several nozzles sharing the same specification.
        prepared.m_preserve_project_filament_mapping = true;
        prepared.m_pending_filament_mapping_mode = fmmManual;
        prepared.project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmManual;
    }
    if (!color.empty()) {
        auto* colors = prepared.project_config.option<ConfigOptionStrings>("filament_colour", true);
        colors->values.resize(filament_presets.size(), "#FFFFFF");
        colors->values[filament] = color;
        for (const char* key : {"filament_multi_colour", "filament_colour_type"}) {
            auto* values = prepared.project_config.option<ConfigOptionStrings>(key, true);
            values->values.resize(filament_presets.size());
            values->values[filament] = std::string(key) == "filament_colour_type" ? "1" : color;
        }
    }
    const bool changed = hardware_changed || prepared.filament_presets != filament_presets ||
        !prepared.project_config.diff(project_config).empty() ||
        prepared.m_preserve_project_filament_mapping != m_preserve_project_filament_mapping ||
        prepared.m_pending_filament_mapping_mode != m_pending_filament_mapping_mode;
    if (changed) {
        auto validated = prepared.full_config(); // Validate before committing any material, color or mapping.
        if (const auto* previous = project_config.option<ConfigOptionInts>("filament_map"))
            refresh_remapped_flush_volumes(prepared, validated, previous->values);
        if (runtime_config != nullptr) *runtime_config = validated;
        *this = prepared;
    }
    return changed;
}

bool PresetBundle::set_filament_nozzle_variant(size_t filament, const NozzleVariantInfo &variant,
                                               bool validate_full_config,
                                               DynamicPrintConfig *validated_full_config)
{
    NozzleTransactionGuard guard(*this);
    set_filament_nozzle_variant_impl(filament, variant);
    const bool changed = filament_presets != guard.saved_filament_presets() ||
        !project_config.diff(guard.saved_project_config()).empty();
    if (!changed)
        return false;
    if (validate_full_config || validated_full_config != nullptr) {
        DynamicPrintConfig validated = full_config();
        if (const auto* previous = guard.saved_project_config().option<ConfigOptionInts>("filament_map"))
            refresh_remapped_flush_volumes(*this, validated, previous->values);
        if (validated_full_config != nullptr)
            *validated_full_config = std::move(validated);
    }
    guard.commit();
    return true;
}

void PresetBundle::set_filament_nozzle_variant_impl(size_t filament, const NozzleVariantInfo &variant)
{
    if (filament >= filament_presets.size())
        throw ConfigurationError("Unknown filament slot");
    if (!has_nozzle_type_parameters(printers.get_edited_preset().config))
        throw ConfigurationError("Filament nozzle specifications require type-based presets");
    const auto choices = get_filament_nozzle_variant_choices(filament);
    const auto selected = std::find_if(choices.begin(), choices.end(), [&](const FilamentNozzleVariantChoice &choice) {
        return std::abs(choice.variant.nozzle_diameter - variant.nozzle_diameter) < EPSILON &&
            choice.variant.nozzle_volume_type == variant.nozzle_volume_type;
    });
    if (selected != choices.end() && selected->availability == FilamentNozzleAvailability::InvalidConfiguration)
        throw ConfigurationError(selected->diagnostic.empty() ? "Invalid filament nozzle configuration" : selected->diagnostic);
    if (selected == choices.end() || selected->availability != FilamentNozzleAvailability::Available)
        throw ConfigurationError("No usable installed nozzle for the selected filament specification");

    const std::string diameter = nozzle_source_diameter_text(variant.nozzle_diameter);
    const Preset *source = filaments.find_preset(filament_presets[filament], false);
    if (source == nullptr)
        throw ConfigurationError("Filament preset not found: " + filament_presets[filament]);
    const Preset &recipe = find_nozzle_type_filament_recipe(*source, diameter);
    DynamicPrintConfig recipe_config = nozzle_source_material_recipe(nozzle_type_filament_config(recipe),
        nozzle_type_filament_config(*source), recipe.name, source->name);
    const FilamentRecipeView view(*this, recipe, recipe_config, printers.get_edited_preset().config);
    validate_nozzle_type_parameter_table(view.get(), NozzleParameterTable::Filament, &printers.get_edited_preset().config);
    const std::string recipe_name = recipe.name;
    const bool active = source->name == filaments.get_selected_preset_name();
    m_nozzle_filament_edits[filaments.get_selected_preset_name()] = filaments.get_edited_preset().config;
    m_nozzle_filament_edits[recipe_name] = std::move(recipe_config);
    filament_presets[filament] = recipe_name;
    if (active)
        select_nozzle_type_preset(filaments, recipe_name, m_nozzle_filament_edits);
    else if (recipe_name == filaments.get_selected_preset_name()) {
        filaments.get_edited_preset().config = m_nozzle_filament_edits.at(recipe_name);
        filaments.update_dirty();
    }
    auto *targets = project_config.option<ConfigOptionStrings>("filament_diameter_map", true);
    targets->values.resize(filament_presets.size());
    targets->values[filament] = diameter;
    auto *flows = project_config.option<ConfigOptionInts>("filament_volume_map", true);
    flows->values.resize(filament_presets.size(), int(nvtStandard));
    flows->values[filament] = int(variant.nozzle_volume_type);

    // Only this slot is resolved. An unrelated spare without a recipe must not
    // block the user's choice or cause another material to be substituted.
    const auto compatibility = filament_compatibility_matrix();
    auto *mapping = project_config.option<ConfigOptionInts>("filament_map", true);
    mapping->values.resize(filament_presets.size(), 1);
    const auto usable = [&](size_t physical) {
        const auto *result = compatibility.result(filament, physical);
        return result != nullptr && result->can_use() &&
            std::abs(result->nozzle.diameter - variant.nozzle_diameter) < EPSILON &&
            result->nozzle.volume_type == int(variant.nozzle_volume_type);
    };
    const int current = mapping->values[filament];
    if (current < 1 || !usable(size_t(current - 1))) {
        const int chosen = preferred_filament_nozzle(compatibility, filament, usable, {});
        if (chosen < 0)
            throw ConfigurationError("No usable installed nozzle for the selected filament specification");
        mapping->values[filament] = chosen + 1;
    }
    project_config.option<ConfigOptionInts>("filament_map_2", true)->values = build_filament_map_2(mapping->values);
    sync_project_filament_mapping_mode();
    validate_nozzle_type_parameter_state(project_config, filament_presets.size());
}

std::vector<int> PresetBundle::get_selected_nozzle_variant_indices() const
{
    const int extruder_count = std::max(1, this->get_printer_extruder_count());
    std::vector<int> result(size_t(extruder_count), 0);
    for (size_t i = 0; i < result.size(); ++i)
        result[i] = this->get_selected_nozzle_variant(i).variant_index;
    return result;
}

bool PresetBundle::has_mixed_selected_nozzle_variants() const
{
    const int extruder_count = std::max(1, this->get_printer_extruder_count());
    if (extruder_count <= 1)
        return false;

    const DynamicPrintConfig &printer = printers.get_edited_preset().config;
    // Single-diameter grouping only considers nozzles of the current diameter.
    std::optional<double> active_diameter;
    if (has_nozzle_type_parameters(printer) && !multi_nozzle_diameter_mode_enabled(project_config))
        active_diameter = nozzle_source_diameter(nozzle_source_string(printer, "printer_variant"));

    std::optional<NozzleVariantInfo> first;
    for (int physical_extruder = 0; physical_extruder < extruder_count; ++physical_extruder) {
        const NozzleVariantInfo current = this->get_selected_nozzle_variant(size_t(physical_extruder));
        if (active_diameter && std::abs(current.nozzle_diameter - *active_diameter) >= EPSILON)
            continue;
        if (!first)
            first = current;
        else if (std::abs(current.nozzle_diameter - first->nozzle_diameter) >= EPSILON ||
                 current.nozzle_volume_type != first->nozzle_volume_type)
            return true;
    }
    return false;
}

std::vector<bool> PresetBundle::get_print_preset_nozzle_compatibility(const Preset &preset, bool hard_limits) const
{
    const int extruder_count = std::max(1, this->get_printer_extruder_count());
    const bool check_nozzle_variant = hard_limits || extruder_count > 1 || this->has_structured_nozzle_variants();
    std::vector<bool> compatible(size_t(extruder_count), preset.type != Preset::TYPE_PRINT || !check_nozzle_variant);
    if (preset.type != Preset::TYPE_PRINT || !check_nozzle_variant)
        return compatible;
    const DynamicPrintConfig &printer = printers.get_edited_preset().config;
    const bool type_parameters = has_nozzle_type_parameters(printer);
    if (type_parameters && !has_nozzle_type_parameters(preset.config))
        return compatible;

    const auto *layer_height = preset.config.option<ConfigOptionFloat>("layer_height");
    const auto *initial_layer_height = preset.config.option<ConfigOptionFloat>("initial_layer_print_height");
    if (layer_height == nullptr || initial_layer_height == nullptr)
        return compatible;

    const bool multi = multi_nozzle_diameter_mode_enabled(project_config);
    const auto *drives = type_parameters
        ? dynamic_cast<const ConfigOptionVector<int> *>(printer.option("extruder_type")) : nullptr;
    std::optional<int> subdivision = multi ? std::nullopt : std::optional<int>{1};
    for (int extruder_id = 0; extruder_id < extruder_count; ++extruder_id) {
        // Layer-height checks use installed hardware, with no need for its catalog index.
        const size_t nozzle = size_t(extruder_id);
        const NozzleVariantInfo variant = type_parameters ? installed_type_nozzle(printer, nozzle, multi)
                                                           : get_selected_nozzle_variant(nozzle);
        if (type_parameters) {
            if (drives == nullptr || (drives->size() != 1 && drives->size() != size_t(extruder_count)) ||
                find_nozzle_type_parameter_row(preset.config, NozzleParameterTable::Process,
                    ExtruderType(drives->values[drives->size() == 1 ? 0 : size_t(extruder_id)]), variant.nozzle_volume_type) < 0 ||
                (!multi &&
                    std::abs(variant.nozzle_diameter - nozzle_source_diameter(nozzle_source_string(printer, "printer_variant"))) >= EPSILON)) {
                compatible[size_t(extruder_id)] = false;
                continue;
            }
        }
        if (!subdivision) {
            DynamicPrintConfig grid_context = printer;
            grid_context.set_key_value("multi_nozzle_diameter_mode", new ConfigOptionBool(true));
            subdivision = layer_grid_subdivision(grid_context);
        }
        // Source presets keep authored heights; candidate checks use the same
        // fine grid as slicing, independent of the base preset's authored height.
        const double effective_height = layer_height->value / *subdivision;
        const double effective_first = initial_layer_height->value / *subdivision;
        compatible[size_t(extruder_id)] = hard_limits
            ? nozzle_supports_layer_heights(variant.nozzle_diameter, effective_height, effective_first)
            : is_nozzle_compatible_with_layer_heights(
                variant.nozzle_diameter, variant.min_layer_height, variant.max_layer_height,
                effective_height, effective_first);
    }
    return compatible;
}

bool PresetBundle::is_print_preset_compatible_with_nozzle_variants(const Preset &preset, bool hard_limits) const
{
    // Filter the process list separately from per-nozzle compatibility: an invalid
    // authored height must not invalidate the current filament mapping.
    if (hard_limits && preset.type == Preset::TYPE_PRINT && multi_nozzle_diameter_mode_enabled(project_config)) {
        const auto &printer = printers.get_edited_preset().config;
        if (has_nozzle_type_parameters(printer)) {
            const auto *height = preset.config.option<ConfigOptionFloat>("layer_height");
            const auto *first = preset.config.option<ConfigOptionFloat>("initial_layer_print_height");
            if (!height || !first || !nozzle_supports_layer_heights(primary_nozzle_diameter(printer) + EPSILON,
                                                                     height->value, first->value))
                return false;
        }
    }
    const std::vector<bool> compatible = this->get_print_preset_nozzle_compatibility(preset, hard_limits);
    return std::any_of(compatible.begin(), compatible.end(), [](bool value) { return value; });
}

DynamicPrintConfig PresetBundle::full_config(ConfigPurpose purpose) const
{
    return (this->printers.get_edited_preset().printer_technology() == ptFFF) ?
        this->full_fff_config(purpose) :
        this->full_sla_config();
}

DynamicPrintConfig PresetBundle::full_config_secure(ConfigPurpose purpose) const
{
    DynamicPrintConfig config = this->full_config(purpose);
    config.erase("process_variant_source_indices");
    //FIXME legacy, the keys should not be there after conversion to a Physical Printer profile.
    clear_project_connection_options(config);
    return config;
}

const std::set<std::string> ignore_settings_list ={
    "inherits",
    "print_settings_id", "filament_settings_id", "printer_settings_id"
};

DynamicPrintConfig PresetBundle::full_fff_config(ConfigPurpose purpose) const
{
    // Check each source table before defaults are merged or rows are projected.
    const DynamicPrintConfig &printer_config = this->printers.get_edited_preset().config;
    const DynamicPrintConfig &process_config = this->prints.get_edited_preset().config;
    const bool type_parameters = has_nozzle_type_parameters(printer_config);
    const auto capabilities = nozzle_preset_capabilities(printer_config);
    if (type_parameters) {
        if (!has_nozzle_type_parameters(process_config))
            throw ConfigurationError("Printer and process parameter formats differ");
        const bool multi = multi_nozzle_diameter_mode_enabled(this->project_config);
        if (multi && !capabilities.supports_multi_diameter())
            throw ConfigurationError("Missing multi_diameter_base_variant for " + this->printers.get_selected_preset_name());
        if (!capabilities.allows_mode(multi))
            throw ConfigurationError("Printer preset does not support the selected nozzle diameter mode");
        if (!nozzle_type_source_matches_printer(process_config, this->printers.get_selected_preset_name()))
            throw ConfigurationError("Synchronize nozzle mode and source presets before building the runtime configuration");
        validate_nozzle_type_parameter_state(this->project_config, this->filament_presets.size());
    } else {
        require_nozzle_type_runtime_ready(printer_config);
        require_nozzle_type_runtime_ready(process_config);
        require_nozzle_type_runtime_ready(this->project_config);
    }
    validate_nozzle_parameter_table(printer_config, NozzleParameterTable::Printer);
    validate_nozzle_parameter_table(process_config, NozzleParameterTable::Process, &printer_config);
    // Shared tables stay complete in projects. Legacy diameter sibling profiles
    // retain their existing compact storage outside structured nozzle catalogs.
    const bool project_table = purpose == ConfigPurpose::Project &&
        (type_parameters || this->has_structured_nozzle_variants());
    DynamicPrintConfig out;
    out.apply(FullPrintConfig::defaults());
    if (type_parameters) {
        prepare_nozzle_type_parameter_defaults(out, NozzleParameterTable::Printer, &printer_config);
        prepare_nozzle_type_parameter_defaults(out, NozzleParameterTable::Process, &process_config);
        prepare_nozzle_type_parameter_defaults(out, NozzleParameterTable::Filament);
    }
    out.apply(this->prints.get_edited_preset().config);
    // Add the default filament preset to have the "filament_preset_id" defined.
    DynamicPrintConfig filament_defaults = this->filaments.default_preset().config;
    if (type_parameters)
        prepare_nozzle_type_parameter_defaults(filament_defaults, NozzleParameterTable::Filament);
    out.apply(filament_defaults);
	out.apply(this->printers.get_edited_preset().config);
    // Only the selected printer may supply these machine capabilities.
    DynamicPrintConfig project_config = this->project_config;
    const char* const machine_capability_keys[] = {
        "multi_diameter_base_variant",
        "printer_nozzle_diameter_mode",
        "pathological_segment_protection_enable",
        "xy_step_dist",
        "e_step_dist",
        "mcu_pool_total",
        "nozzle_pool_total"
    };
    bool removed_machine_capability = false;
    for (const char* key : machine_capability_keys) {
        if (project_config.has(key)) {
            project_config.erase(key);
            removed_machine_capability = true;
        }
    }
    if (removed_machine_capability)
        BOOST_LOG_TRIVIAL(warning)
            << "[PathologicalProbe][ProjectConfig] ignored machine capability keys"
            << " source=project_config";
    out.apply(project_config);
    if (const auto *pending = out.option<ConfigOptionBools>("filament_replacement_pending");
        pending && (!project_table || std::none_of(pending->values.begin(), pending->values.end(), [](bool flag) { return flag; })))
        out.erase("filament_replacement_pending");
    // Make older packages self-contained when the project is saved again.
    if (capabilities.supports_multi_diameter())
        out.opt_string("multi_diameter_base_variant", true) = capabilities.base_variant;
    // In-plate toolchanging is a target-printer capability, never a project override.
    const auto* in_plate = this->printers.get_edited_preset().config.option<ConfigOptionBool>("prime_tower_toolchange_at_start");
    out.set_key_value("prime_tower_toolchange_at_start", new ConfigOptionBool(in_plate != nullptr && in_plate->value));
    if (type_parameters) {
        // Sources use named types only. Remove legacy defaults before runtime
        // projection creates the physical printer/process IDs that the engine needs.
        for (const char *key : {"printer_extruder_variant", "print_extruder_variant", "filament_extruder_variant",
                               "printer_extruder_id", "print_extruder_id", "printer_nozzle_variant",
                               "print_nozzle_variant", "filament_nozzle_variant"})
            out.erase(key);
    }

    const int selected_extruder_count = std::max(1, this->get_printer_extruder_count());
    const std::vector<int> nozzle_variant_indices = this->get_selected_nozzle_variant_indices();
    const bool structured_nozzle_variants = this->has_structured_nozzle_variants();
    const bool materialize_nozzle_variants = structured_nozzle_variants || selected_extruder_count > 1;
    if (materialize_nozzle_variants) {
        auto *active_diameters = out.option<ConfigOptionFloats>("nozzle_diameter", true);
        active_diameters->values.resize(size_t(selected_extruder_count), 0.4);
        for (size_t i = 0; i < active_diameters->values.size(); ++i) {
            const NozzleVariantInfo selected = this->get_selected_nozzle_variant(i);
            if (selected.nozzle_diameter > 0.0)
                active_diameters->values[i] = selected.nozzle_diameter;
        }
    }

    // BBS
    size_t  num_filaments = this->filament_presets.size();
    if (type_parameters && num_filaments == 0)
        throw ConfigurationError("No filament selected for the runtime configuration");
    std::vector<int> filament_row_owners;
    std::vector<int> filament_maps(num_filaments, 1);
    std::vector<int> filament_volume_maps(num_filaments, int(nvtStandard));
    if (const auto *map = out.option<ConfigOptionInts>("filament_map")) {
        for (size_t i = 0; i < std::min(num_filaments, map->values.size()); ++i)
            filament_maps[i] = type_parameters && project_table ? map->values[i] : std::max(1, map->values[i]);
    }
    if (const auto *map = out.option<ConfigOptionInts>("filament_volume_map")) {
        for (size_t i = 0; i < std::min(num_filaments, map->values.size()); ++i)
            filament_volume_maps[i] = map->values[i];
    }

    int extruder_count = 1;
    out.support_different_extruders(extruder_count);
    std::vector<NozzleVolumeType> nozzle_volume_types(size_t(std::max(1, extruder_count)), nvtStandard);
    if (const auto *defaults = dynamic_cast<const ConfigOptionVector<int> *>(out.option("default_nozzle_volume_type"))) {
        for (size_t i = 0; i < nozzle_volume_types.size(); ++i)
            nozzle_volume_types[i] = NozzleVolumeType(defaults->get_at(i));
    }
    const bool has_nozzle_variant_volume_types = type_parameters || (structured_nozzle_variants &&
                                                 this->printers.get_edited_preset().config.has("nozzle_variant_volume_types"));
    if (has_nozzle_variant_volume_types) {
        for (size_t i = 0; i < nozzle_volume_types.size(); ++i)
            nozzle_volume_types[i] = this->get_selected_nozzle_variant(i).nozzle_volume_type;
    } else {
        for (size_t i = 0; i < num_filaments; ++i) {
            const size_t physical_idx = size_t(filament_maps[i] - 1);
            if (physical_idx < nozzle_volume_types.size() && filament_volume_maps[i] >= int(nvtStandard) &&
                filament_volume_maps[i] <= int(nvtMaxNozzleVolumeType))
                nozzle_volume_types[physical_idx] = NozzleVolumeType(filament_volume_maps[i]);
        }
    }
    auto *active_volume_types = out.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true);
    active_volume_types->values.assign(nozzle_volume_types.begin(), nozzle_volume_types.end());

    const bool variant_schema = this->printers.get_edited_preset().config.has("extruder_variant_list");
    std::vector<int> process_variant_source_indices(nozzle_volume_types.size());
    for (size_t index = 0; index < process_variant_source_indices.size(); ++index)
        process_variant_source_indices[index] = int(index);
    if (type_parameters && !project_table) {
        project_nozzle_type_parameter_table(out, printer_config, printer_config, NozzleParameterTable::Printer);
        process_variant_source_indices = project_nozzle_type_parameter_table(out, process_config, printer_config,
                                                                             NozzleParameterTable::Process);
    } else if (variant_schema && !project_table) {
        const unsigned int printer_motion_stride =
            unsigned(out.printer_motion_option_stride());
        out.set_key_value("machine_limits_per_nozzle",
                          new ConfigOptionBool(out.printer_motion_options_per_nozzle()));
        out.select_extruder_variant_values(out, nozzle_volume_types, printer_options_with_variant_2,
                                           "printer_extruder_id", "printer_extruder_variant",
                                           printer_motion_stride, 0,
                                           nozzle_variant_indices, "printer_nozzle_variant");
        std::set<std::string> printer_variant_options = printer_options_with_variant_1;
        if (this->printers.get_edited_preset().config.has("printer_nozzle_variant")) {
            printer_variant_options.insert("min_layer_height");
            printer_variant_options.insert("max_layer_height");
        }
        out.select_extruder_variant_values(out, nozzle_volume_types, printer_variant_options,
                                           "printer_extruder_id", "printer_extruder_variant", 1, 0,
                                           nozzle_variant_indices, "printer_nozzle_variant");
        process_variant_source_indices = out.select_extruder_variant_values(
            out, nozzle_volume_types, print_options_with_variant,
            "print_extruder_id", "print_extruder_variant", 1, 0,
            nozzle_variant_indices, "print_nozzle_variant");
        // Runtime process vectors are compacted to physical-extruder order above, while
        // object / part / layer-range overrides remain sparse in Process source-row order.
        // Carry the resolved source indices only in the materialized slicing config so
        // Print::apply can merge those sparse overrides without changing preset storage.
    }
    if (!project_table)
        out.set_key_value("process_variant_source_indices",
                          new ConfigOptionInts(process_variant_source_indices));
    else
        out.erase("process_variant_source_indices");
    // A legacy profile without diameter-specific layer-height rows still has
    // to remain safe for a smaller nozzle. Run this after variant selection so
    // complete parameter packages retain their exact per-variant values.
    if (!type_parameters && !project_table && materialize_nozzle_variants &&
        !this->printers.get_edited_preset().config.has("printer_nozzle_variant")) {
        auto *active_diameters = out.option<ConfigOptionFloats>("nozzle_diameter", true);
        auto *max_layer_heights = out.option<ConfigOptionFloats>("max_layer_height", true);
        max_layer_heights->values.resize(active_diameters->values.size(), 0.0);
        for (size_t i = 0; i < active_diameters->values.size(); ++i) {
            const double safe_max = 0.75 * active_diameters->values[i];
            if (max_layer_heights->values[i] <= 0.0 || max_layer_heights->values[i] > safe_max)
                max_layer_heights->values[i] = safe_max;
        }
    }
    auto* extruder_diameter = dynamic_cast<const ConfigOptionFloats*>(out.option("nozzle_diameter"));
    // Collect the "compatible_printers_condition" and "inherits" values over all presets (print, filaments, printers) into a single vector.
    std::vector<std::string> compatible_printers_condition;
    std::vector<std::string> compatible_prints_condition;
    std::vector<std::string> inherits;
    std::vector<std::string> filament_ids;
    std::vector<std::string> print_compatible_printers;
    //BBS: add logic for settings check between different system presets
    std::vector<std::string> different_settings;
    std::string different_print_settings, different_printer_settings;
    compatible_printers_condition.emplace_back(this->prints.get_edited_preset().compatible_printers_condition());

    const ConfigOptionStrings* compatible_printers =  (const_cast<PresetBundle*>(this))->prints.get_edited_preset().config.option<ConfigOptionStrings>("compatible_printers", false);
    if (compatible_printers)
        print_compatible_printers = compatible_printers->values;
    //BBS: add logic for settings check between different system presets
    std::string print_inherits = this->prints.get_edited_preset().inherits();
    inherits                     .emplace_back(print_inherits);
    const Preset* print_parent_preset =  this->prints.get_selected_preset_parent();
    if (print_parent_preset) {
        std::vector<std::string> dirty_options = this->prints.dirty_options_without_option_list(&(this->prints.get_edited_preset()), print_parent_preset, ignore_settings_list, false);
        if (!dirty_options.empty()) {
            different_print_settings = Slic3r::escape_strings_cstyle(dirty_options);
        }
    }
    different_settings.emplace_back(different_print_settings);

    auto prepare_type_runtime_filament = [&](DynamicPrintConfig &config, const Preset &source,
                                              const DynamicPrintConfig &source_config, size_t slot, int physical) {
        if (!has_nozzle_type_parameters(source_config))
            throw ConfigurationError("Material recipe does not use type-based parameters: " + source.name);
        validate_nozzle_type_parameter_table(source_config, NozzleParameterTable::Filament, &printer_config);
        const auto *targets = this->project_config.option<ConfigOptionStrings>("filament_diameter_map");
        const std::string target = !multi_nozzle_diameter_mode_enabled(this->project_config)
            ? nozzle_source_string(printer_config, "printer_variant")
            : targets != nullptr && slot < targets->size() ? targets->values[slot] : std::string();
        const auto *drives = dynamic_cast<const ConfigOptionVector<int> *>(printer_config.option("extruder_type"));
        const bool valid_physical = physical >= 1 && size_t(physical) <= nozzle_volume_types.size();
        const bool multi = multi_nozzle_diameter_mode_enabled(this->project_config);
        const bool resolved = !target.empty() && nozzle_type_recipe_matches(source, target) && valid_physical &&
            std::abs(get_selected_nozzle_variant(size_t(physical - 1)).nozzle_diameter - nozzle_source_diameter(target)) < EPSILON &&
            (!multi || filament_volume_maps[slot] == int(nozzle_volume_types[size_t(physical - 1)])) &&
            drives != nullptr && (drives->size() == 1 || drives->size() == nozzle_volume_types.size()) &&
            find_nozzle_type_parameter_row(source_config, NozzleParameterTable::Filament,
                ExtruderType(drives->values[drives->size() == 1 ? 0 : size_t(physical - 1)]),
                nozzle_volume_types[size_t(physical - 1)]) >= 0;
        if (resolved) {
            project_nozzle_type_parameter_table(config, source_config, printer_config, NozzleParameterTable::Filament, physical);
            return;
        }
        // An unused spare can retain display values. Empty runtime type means unresolved;
        // the common validator rejects it as soon as this material is actually used.
        config = source_config;
        for (const std::string &key : filament_options_with_variant)
            if (auto *values = dynamic_cast<ConfigOptionVectorBase *>(config.option(key)))
                if (values->size() > 1) values->resize(1);
        config.set_key_value("filament_nozzle_types", new ConfigOptionStrings({std::string()}));
        config.erase("filament_nozzle_variant");
        config.erase("filament_self_index");
    };

    const auto is_project_row = [type_parameters](const std::string &key) {
        return type_parameters ? key == "filament_nozzle_types" ||
            nozzle_type_parameter_storage(NozzleParameterTable::Filament, key) == NozzleTypeParameterStorage::Type :
            filament_options_with_variant.count(key) != 0;
    };
    auto prepare_project_filament = [&filament_row_owners, &is_project_row, type_parameters](DynamicPrintConfig &config, size_t filament_id) {
        if (type_parameters)
            validate_nozzle_type_parameter_table(config, NozzleParameterTable::Filament);
        else
            validate_filament_variant_table(config);
        const auto *variants = config.option<ConfigOptionStrings>(type_parameters ? "filament_nozzle_types" : "filament_extruder_variant");
        const size_t rows = variants == nullptr || variants->empty() ? 1 : variants->size();
        for (const std::string &key : config.keys()) {
            if (!is_project_row(key))
                continue;
            ConfigOption *option = config.option(key);
            if (option == nullptr)
                continue; // The shared variant key set also lists options unavailable in this build.
            auto *values = dynamic_cast<ConfigOptionVectorBase *>(option);
            if (values == nullptr)
                throw ConfigurationError("Invalid project filament parameter: " + key);
            if (values->size() == 1 && rows > 1)
                values->resize(rows, values);
            else if (values->size() != rows)
                throw ConfigurationError("Invalid project filament row count: " + key);
        }
        filament_row_owners.insert(filament_row_owners.end(), rows, int(filament_id));
    };

    if (num_filaments <= 1) {
        const Preset *single_source = type_parameters && num_filaments == 1
            ? this->filaments.find_preset(this->filament_presets.front(), false) : &this->filaments.get_edited_preset();
        if (single_source == nullptr)
            throw ConfigurationError("Filament preset not found");
        const FilamentRecipeView view(*this, *single_source,
                                      type_parameters ? nozzle_type_filament_config(*single_source) : single_source->config,
                                      printer_config);
        DynamicPrintConfig filament_config = view.get();
        if (!type_parameters)
            require_nozzle_type_runtime_ready(filament_config);
        validate_nozzle_parameter_table(filament_config, NozzleParameterTable::Filament, &printer_config);
        if (project_table)
            prepare_project_filament(filament_config, 1);
        if (!project_table && num_filaments == 1) {
            const int physical_extruder = filament_maps.empty() ? 1 : filament_maps.front();
            if (type_parameters)
                prepare_type_runtime_filament(filament_config, *single_source, view.get(), 0, physical_extruder);
            else if (variant_schema)
                filament_config.select_extruder_variant_values(out, nozzle_volume_types, filament_options_with_variant,
                                                               "", "filament_extruder_variant", 1, physical_extruder,
                                                               nozzle_variant_indices, "filament_nozzle_variant");
        }
        out.apply(filament_config);
        compatible_printers_condition.emplace_back(Preset::compatible_printers_condition(filament_config));
        compatible_prints_condition  .emplace_back(Preset::compatible_prints_condition(filament_config));
        //BBS: add logic for settings check between different system presets
        //std::string filament_inherits = this->filaments.get_edited_preset().inherits();
        std::string current_preset_name = this->filament_presets[0];
        const Preset* preset = this->filaments.find_preset(current_preset_name, true);
        std::string filament_inherits = type_parameters ? Preset::inherits(filament_config) : preset->inherits();
        inherits                     .emplace_back(filament_inherits);
        filament_ids.emplace_back(single_source->filament_id);

        std::string different_filament_settings;
        const Preset* filament_parent_preset = type_parameters
            ? this->filaments.get_preset_parent(*single_source) : this->filaments.get_selected_preset_parent();
        if (filament_parent_preset) {
            std::vector<std::string> dirty_options = this->filaments.dirty_options_without_option_list(single_source, filament_parent_preset, ignore_settings_list, false);
            if (!dirty_options.empty()) {
                different_filament_settings = Slic3r::escape_strings_cstyle(dirty_options);
            }
        }

        different_settings.emplace_back(different_filament_settings);
    } else {
        // Retrieve filament presets and build a single config object for them.
        // First collect the filament configurations based on the user selection of this->filament_presets.
        // Here this->filaments.find_preset() and this->filaments.first_visible() return the edited copy of the preset if active.
        std::vector<DynamicPrintConfig> filament_variant_configs;
        std::vector<const DynamicPrintConfig*> filament_configs;
        std::vector<const Preset*> filament_presets;
        filament_variant_configs.reserve(num_filaments);
        filament_configs.reserve(num_filaments);
        filament_presets.reserve(num_filaments);
        // In single-diameter mode, projection depends on the recipe and physical
        // nozzle only. Reuse it across colors within this one config build.
        // Multi-diameter targets and project row ownership are slot-specific.
        const bool reuse_projection = type_parameters && !project_table && !multi_nozzle_diameter_mode_enabled(this->project_config);
        std::map<std::pair<std::string, int>, size_t> projected_slots;
        for (const std::string& filament_preset_name : this->filament_presets) {
            const Preset* preset = this->filaments.find_preset(filament_preset_name, !type_parameters);
            if (preset == nullptr)
                throw ConfigurationError("Filament preset not found: " + filament_preset_name);
            filament_presets.emplace_back(preset);
            if (reuse_projection) {
                const size_t slot = filament_variant_configs.size();
                const auto [it, inserted] = projected_slots.emplace(std::make_pair(filament_preset_name, filament_maps.at(slot)), slot);
                if (!inserted) {
                    // Keep independent copies for per-slot metadata below.
                    filament_variant_configs.emplace_back(filament_variant_configs[it->second]);
                    filament_configs.emplace_back(&filament_variant_configs.back());
                    continue;
                }
            }
            const FilamentRecipeView view(*this, *preset, type_parameters ? nozzle_type_filament_config(*preset) : preset->config,
                                          printer_config);
            const DynamicPrintConfig &source_config = view.get();
            if (!type_parameters)
                require_nozzle_type_runtime_ready(source_config);
            validate_nozzle_parameter_table(source_config, NozzleParameterTable::Filament, &printer_config);
            filament_variant_configs.emplace_back(source_config);
            if (project_table)
                prepare_project_filament(filament_variant_configs.back(), filament_variant_configs.size());
            else if (type_parameters) {
                const size_t filament_idx = filament_variant_configs.size() - 1;
                prepare_type_runtime_filament(filament_variant_configs.back(), *preset, source_config, filament_idx, filament_maps.at(filament_idx));
            } else if (variant_schema) {
                const size_t filament_idx = filament_variant_configs.size() - 1;
                filament_variant_configs.back().select_extruder_variant_values(
                    out, nozzle_volume_types, filament_options_with_variant, "", "filament_extruder_variant", 1,
                    filament_idx < filament_maps.size() ? filament_maps[filament_idx] : 1,
                    nozzle_variant_indices, "filament_nozzle_variant");
            }
            filament_configs.emplace_back(&filament_variant_configs.back());
        }
        while (filament_configs.size() < num_filaments) {
            const Preset* preset = &this->filaments.first_visible();
            filament_presets.emplace_back(preset);
            require_nozzle_type_runtime_ready(preset->config);
            validate_nozzle_parameter_table(preset->config, NozzleParameterTable::Filament, &printer_config);
            filament_variant_configs.emplace_back(preset->config);
            const size_t filament_idx = filament_variant_configs.size() - 1;
            if (project_table)
                prepare_project_filament(filament_variant_configs.back(), filament_variant_configs.size());
            else if (variant_schema)
                filament_variant_configs.back().select_extruder_variant_values(
                    out, nozzle_volume_types, filament_options_with_variant, "", "filament_extruder_variant", 1,
                    filament_idx < filament_maps.size() ? filament_maps[filament_idx] : 1,
                    nozzle_variant_indices, "filament_nozzle_variant");
            filament_configs.emplace_back(&filament_variant_configs.back());
        }
        for (int index = 0; index < num_filaments; index++) {
            const DynamicPrintConfig *cfg = filament_configs[index];
            const Preset *preset = filament_presets[index];
            // The compatible_prints/printers_condition() returns a reference to configuration key, which may not yet exist.
            DynamicPrintConfig &cfg_rw = *const_cast<DynamicPrintConfig*>(cfg);
            compatible_printers_condition.emplace_back(Preset::compatible_printers_condition(cfg_rw));
            compatible_prints_condition  .emplace_back(Preset::compatible_prints_condition(cfg_rw));

            //BBS: add logic for settings check between different system presets
            std::string filament_inherits = Preset::inherits(cfg_rw);
            inherits                     .emplace_back(filament_inherits);
            filament_ids.emplace_back(preset->filament_id);
            std::string different_filament_settings;

            const Preset* filament_parent_preset = nullptr;
            if (preset->is_system || preset->is_default) {
                bool is_selected = this->filaments.get_selected_preset_name() == preset->name;
                if (is_selected) {
                    //use the real preset
                    filament_parent_preset = const_cast<PresetBundle*>(this)->filaments.find_preset(preset->name, false, true);
                }
                else {
                    filament_parent_preset = preset;
                }
            }
            else if (!filament_inherits.empty())
                filament_parent_preset =  const_cast<PresetBundle*>(this)->filaments.find_preset(filament_inherits, false, true);

            if (filament_parent_preset) {
                // cfg_rw has already been materialized to the currently selected
                // physical nozzle. Its vector rows no longer have the same
                // meaning as the source preset's nozzle-variant rows, so comparing
                // them marks untouched K3 presets as modified. Compare the source
                // preset configuration instead; it still contains any real edits.
                std::vector<std::string> dirty_options = preset->config.diff(filament_parent_preset->config);
                if (!dirty_options.empty()) {
                    auto iter = dirty_options.begin();
                    while (iter != dirty_options.end()) {
                        if (ignore_settings_list.find(*iter) != ignore_settings_list.end()) {
                            iter = dirty_options.erase(iter);
                        }
                        else {
                            ++iter;
                        }
                    }
                    different_filament_settings = Slic3r::escape_strings_cstyle(dirty_options);
                }
            }

            different_settings.emplace_back(different_filament_settings);
        }

        // loop through options and apply them to the resulting config.
        for (const t_config_option_key &key : this->filaments.default_preset().config.keys()) {
            if (!type_parameters && key == "filament_nozzle_types")
                continue; // Empty type identities must stay empty for ordinary presets.
			if (key == "compatible_prints" || key == "compatible_printers")
				continue;
            // Get a destination option.
            ConfigOption *opt_dst = out.option(key, false);
            if (type_parameters && (opt_dst == nullptr || key == "filament_nozzle_variant" || key == "filament_self_index"))
                continue;
            if (project_table && is_project_row(key)) {
                auto *destination = dynamic_cast<ConfigOptionVectorBase *>(opt_dst);
                if (destination == nullptr)
                    throw ConfigurationError("Invalid project filament parameter: " + key);
                std::vector<const ConfigOptionVectorBase *> sources;
                sources.reserve(filament_configs.size());
                size_t total_rows = 0;
                for (size_t slot = 0; slot < filament_configs.size(); ++slot) {
                    const auto *source = dynamic_cast<const ConfigOptionVectorBase *>(filament_configs[slot]->option(key));
                    const size_t expected_rows = size_t(std::count(filament_row_owners.begin(), filament_row_owners.end(), int(slot + 1)));
                    if (source == nullptr || source->type() != destination->type() || source->empty() || source->size() != expected_rows)
                        throw ConfigurationError("Invalid project filament rows for material " + std::to_string(slot + 1) + ": " + key);
                    sources.push_back(source);
                    total_rows += source->size();
                }
                if (sources.empty() || total_rows != filament_row_owners.size())
                    throw ConfigurationError("Invalid project filament row ownership: " + key);
                // Identity columns have empty registered defaults. Seed from a
                // verified source, then overwrite every row with its actual value.
                destination->resize(total_rows, sources.front());
                size_t output_row = 0;
                for (const ConfigOptionVectorBase *source : sources) {
                    for (size_t row = 0; row < source->size(); ++row)
                        destination->set_at(source, output_row++, row);
                }
                continue;
            }
            if (opt_dst->is_scalar()) {
                // Get an option, do not create if it does not exist.
                const ConfigOption *opt_src = filament_configs.front()->option(key);
                if (opt_src != nullptr)
                    opt_dst->set(opt_src);
            } else {
                // BBS
                ConfigOptionVectorBase* opt_vec_dst = static_cast<ConfigOptionVectorBase*>(opt_dst);
                {
                    std::vector<const ConfigOption*> filament_opts(num_filaments, nullptr);
                    // Setting a vector value from all filament_configs.
                    for (size_t i = 0; i < filament_opts.size(); ++i)
                        filament_opts[i] = filament_configs[i]->option(key);
                    opt_vec_dst->set(filament_opts);
                }
            }
        }
    }

    if (type_parameters && project_table)
        out.apply_only(this->project_config, {"filament_colour", "filament_multi_colour", "filament_colour_type"});

    // Row ownership belongs to project storage, never to the compact slicing config.
    if (project_table)
        out.set_key_value("filament_self_index", new ConfigOptionInts(std::move(filament_row_owners)));
    else
        out.erase("filament_self_index");

    //BBS: add logic for settings check between different system presets
    std::string printer_inherits = this->printers.get_edited_preset().inherits();
    // Don't store the "compatible_printers_condition" for the printer profile, there is none.
    inherits                     .emplace_back(printer_inherits);
    const Preset* printer_parent_preset =  this->printers.get_selected_preset_parent();
    if (printer_parent_preset) {
        std::vector<std::string> dirty_options = this->printers.dirty_options_without_option_list(&(this->printers.get_edited_preset()), printer_parent_preset, ignore_settings_list, false);
        if (!dirty_options.empty()) {
            different_printer_settings = Slic3r::escape_strings_cstyle(dirty_options);
        }
    }
    different_settings.emplace_back(different_printer_settings);

    // These value types clash between the print and filament profiles. They should be renamed.
    out.erase("compatible_prints");
    out.erase("compatible_prints_condition");
    out.erase("compatible_printers");
    out.erase("compatible_printers_condition");
    out.erase("inherits");
    //BBS: add logic for settings check between different system presets
    out.erase("different_settings_to_system");

    // A tower wall may use a physical filament only. Do not clamp a stale
    // or virtual ID to the last physical filament, which would select a different material.
    auto *tower_filament = out.option<ConfigOptionInt>("wipe_tower_filament");
    if (!project_table && (tower_filament->value < 0 || size_t(tower_filament->value) > num_filaments))
        tower_filament->value = 0;

    static const char *keys[] = { "support_filament", "support_interface_filament" };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++ i) {
        std::string key = std::string(keys[i]);
        auto *opt = dynamic_cast<ConfigOptionInt*>(out.option(key, false));
        assert(opt != nullptr);
        if (!project_table)
            opt->value = boost::algorithm::clamp<int>(opt->value, 0, int(num_filaments));
    }

    out.option<ConfigOptionString >("print_settings_id",    true)->value  = this->prints.get_selected_preset_name();
    out.option<ConfigOptionStrings>("filament_settings_id", true)->values = this->filament_presets;
    out.option<ConfigOptionString >("printer_settings_id",  true)->value  = this->printers.get_selected_preset_name();
    out.option<ConfigOptionStrings>("filament_ids", true)->values = filament_ids;
    out.option<ConfigOptionInts>("filament_map", true)->values        = filament_maps;
    out.option<ConfigOptionInts>("filament_map_2", true)->values      = build_filament_map_2(filament_maps);
    if (type_parameters && !multi_nozzle_diameter_mode_enabled(this->project_config) && !project_table) {
        for (size_t filament = 0; filament < filament_maps.size(); ++filament) {
            const int physical_nozzle = filament_maps[filament];
            if (physical_nozzle < 1 || size_t(physical_nozzle) > nozzle_volume_types.size())
                throw ConfigurationError("Invalid nozzle parameter schema: filament maps to an unknown physical nozzle");
            filament_volume_maps[filament] = int(nozzle_volume_types[size_t(physical_nozzle - 1)]);
        }
    }
    out.option<ConfigOptionInts>("filament_volume_map", true)->values = filament_volume_maps;

    // Serialize the collected "compatible_printers_condition" and "inherits" fields.
    // There will be 1 + num_exturders fields for "inherits" and 2 + num_extruders for "compatible_printers_condition" stored.
    // The vector will not be stored if all fields are empty strings.
    auto add_if_some_non_empty = [&out](std::vector<std::string> &&values, const std::string &key) {
        bool nonempty = false;
        for (const std::string &v : values)
            if (! v.empty()) {
                nonempty = true;
                break;
            }
        if (nonempty)
            out.set_key_value(key, new ConfigOptionStrings(std::move(values)));
    };
    add_if_some_non_empty(std::move(compatible_printers_condition), "compatible_machine_expression_group");
    add_if_some_non_empty(std::move(compatible_prints_condition),   "compatible_process_expression_group");
    add_if_some_non_empty(std::move(inherits),                      "inherits_group");
    //BBS: add logic for settings check between different system presets
    add_if_some_non_empty(std::move(different_settings),            "different_settings_to_system");
    add_if_some_non_empty(std::move(print_compatible_printers),     "print_compatible_printers");

	out.option<ConfigOptionEnumGeneric>("printer_technology", true)->value = ptFFF;
    if (type_parameters && project_table) {
        for (const char *key : {"printer_extruder_id", "print_extruder_id", "printer_nozzle_variant",
                               "print_nozzle_variant", "filament_nozzle_variant", "process_variant_source_indices"})
            out.erase(key);
    }
    if (project_table)
        has_project_filament_table(out);
    if (type_parameters && !project_table) {
        validate_nozzle_type_runtime_config(out);
        // Project files keep their source limits for switching back to single-diameter mode.
        // Runtime consumers (including the editor and CLI) see the installed nozzle windows.
        if (is_multi_diameter_execution_candidate(out)) {
            project_nozzle_retraction_lengths(out);
            const auto &diameters = out.option<ConfigOptionFloats>("nozzle_diameter")->values;
            const auto project_limits = [&](const char *key, auto limit) {
                auto *limits = out.option<ConfigOptionFloats>(key);
                if (!limits || limits->empty()) return;
                if (limits->size() == 1)
                    limits->values.resize(diameters.size(), limits->values.front());
                if (limits->size() != diameters.size()) return;
                for (size_t i = 0; i < diameters.size(); ++i)
                    limits->values[i] = limit(diameters[i], limits->values[i]);
            };
            project_limits("min_layer_height", multi_nozzle_min_layer_height);
            project_limits("max_layer_height", multi_nozzle_max_layer_height);
        }
    }
    return out;
}

DynamicPrintConfig PresetBundle::full_sla_config() const
{
    DynamicPrintConfig out;
    out.apply(SLAFullPrintConfig::defaults());
    out.apply(this->sla_prints.get_edited_preset().config);
    out.apply(this->sla_materials.get_edited_preset().config);
    out.apply(this->printers.get_edited_preset().config);
    // There are no project configuration values as of now, the project_config is reserved for FFF printers.
//    out.apply(this->project_config);

    // Collect the "compatible_printers_condition" and "inherits" values over all presets (sla_prints, sla_materials, printers) into a single vector.
    std::vector<std::string> compatible_printers_condition;
	std::vector<std::string> compatible_prints_condition;
    std::vector<std::string> inherits;
    compatible_printers_condition.emplace_back(this->sla_prints.get_edited_preset().compatible_printers_condition());
	inherits					 .emplace_back(this->sla_prints.get_edited_preset().inherits());
    compatible_printers_condition.emplace_back(this->sla_materials.get_edited_preset().compatible_printers_condition());
	compatible_prints_condition  .emplace_back(this->sla_materials.get_edited_preset().compatible_prints_condition());
    inherits                     .emplace_back(this->sla_materials.get_edited_preset().inherits());
    inherits                     .emplace_back(this->printers.get_edited_preset().inherits());

    // These two value types clash between the print and filament profiles. They should be renamed.
    out.erase("compatible_printers");
    out.erase("compatible_printers_condition");
    out.erase("inherits");

    out.option<ConfigOptionString >("sla_print_settings_id",    true)->value  = this->sla_prints.get_selected_preset_name();
    out.option<ConfigOptionString >("sla_material_settings_id", true)->value  = this->sla_materials.get_selected_preset_name();
    out.option<ConfigOptionString >("printer_settings_id",      true)->value  = this->printers.get_selected_preset_name();

    // Serialize the collected "compatible_printers_condition" and "inherits" fields.
    // There will be 1 + num_exturders fields for "inherits" and 2 + num_extruders for "compatible_printers_condition" stored.
    // The vector will not be stored if all fields are empty strings.
    auto add_if_some_non_empty = [&out](std::vector<std::string> &&values, const std::string &key) {
        bool nonempty = false;
        for (const std::string &v : values)
            if (! v.empty()) {
                nonempty = true;
                break;
            }
        if (nonempty)
            out.set_key_value(key, new ConfigOptionStrings(std::move(values)));
    };
    add_if_some_non_empty(std::move(compatible_printers_condition), "compatible_machine_expression_group");
    add_if_some_non_empty(std::move(compatible_prints_condition),   "compatible_process_expression_group");
    add_if_some_non_empty(std::move(inherits),                      "inherits_group");

	out.option<ConfigOptionEnumGeneric>("printer_technology", true)->value = ptSLA;
	return out;
}

// Load an external config file containing the print, filament and printer presets.
// Instead of a config file, a G-code may be loaded containing the full set of parameters.
// In the future the configuration will likely be read from an AMF file as well.
// If the file is loaded successfully, its print / filament / printer profiles will be activated.
ConfigSubstitutions PresetBundle::load_config_file(const std::string &path, ForwardCompatibilitySubstitutionRule compatibility_rule)
{
	if (is_gcode_file(path)) {
		DynamicPrintConfig config;
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, gcodefile %1%, compatibility_rule %2%")%path %compatibility_rule;
        DynamicPrintConfig source;
        ConfigSubstitutions config_substitutions = source.load_from_gcode_file(path, compatibility_rule);
        const auto *colours = source.option<ConfigOptionStrings>("filament_colour");
        const auto *ids = source.option<ConfigOptionStrings>("filament_settings_id");
        const size_t filament_count = colours != nullptr ? colours->size() : ids != nullptr ? ids->size() : 1;
        validate_filament_constraint_cardinality(source, filament_count);
        config.apply(FullPrintConfig::defaults());
        config.apply(source);
        restore_filament_constraint_overrides(config, source);
        Preset::normalize(config);
		load_config_file_config(path, true, std::move(config));
		return config_substitutions;
	}

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" can not load config file %1% not from gcode")%path ;
    throw Slic3r::RuntimeError(std::string("Unknown configuration file: ") + path);
    // 1) Try to load the config file into a boost property tree.
    /*boost::property_tree::ptree tree;
    try {
        boost::nowide::ifstream ifs(path);
        boost::property_tree::read_ini(ifs, tree);
    } catch (const std::ifstream::failure &err) {
        throw Slic3r::RuntimeError(std::string("The Config Bundle cannot be loaded: ") + path + "\n\tReason: " + err.what());
    } catch (const boost::property_tree::file_parser_error &err) {
        throw Slic3r::RuntimeError(format("Failed loading the Config Bundle \"%1%\": %2% at line %3%",
        	err.filename(), err.message(), err.line()));
    } catch (const std::runtime_error &err) {
        throw Slic3r::RuntimeError(std::string("Failed loading the preset file: ") + path + "\n\tReason: " + err.what());
    }

    // 2) Continue based on the type of the configuration file.
    ConfigFileType config_file_type = guess_config_file_type(tree);
    ConfigSubstitutions config_substitutions;
    try {
        switch (config_file_type) {
        case CONFIG_FILE_TYPE_UNKNOWN:
            throw Slic3r::RuntimeError(std::string("Unknown configuration file type: ") + path);
        case CONFIG_FILE_TYPE_APP_CONFIG:
            throw Slic3r::RuntimeError(std::string("Invalid configuration file: ") + path + ". This is an application config file.");
    	case CONFIG_FILE_TYPE_CONFIG:
    	{
    		// Initialize a config from full defaults.
    		DynamicPrintConfig config;
    		config.apply(FullPrintConfig::defaults());
            config_substitutions = config.load(tree, compatibility_rule);
    		Preset::normalize(config);
    		load_config_file_config(path, true, std::move(config));
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": normal config, finished, got %1% substitutions")%config_substitutions.size();
            return config_substitutions;
        }
        case CONFIG_FILE_TYPE_CONFIG_BUNDLE:
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": found config bundle");
            return load_config_file_config_bundle(path, tree, compatibility_rule);
        }
    } catch (const ConfigurationError &e) {
        throw Slic3r::RuntimeError(format("Invalid configuration file %1%: %2%", path, e.what()));
    }

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(" finished, should not be here");
    // This shall never happen. Suppres compiler warnings.
    assert(false);*/
    return ConfigSubstitutions{};
}

// Old projects store physical nozzle choices in nozzle_diameter instead of project selectors.
static void migrate_legacy_k3_nozzle_selection(PresetBundle &bundle, const DynamicPrintConfig &input)
{
    if (!is_k3_or_f039_model(input) || bundle.printers.get_edited_preset().config.opt_string("printer_model") != "Creality K3")
        return;

    // Never inherit either selector from the project that happened to be open before import.
    const auto *ids = input.option<ConfigOptionStrings>("variant_id");
    const auto *indices = input.option<ConfigOptionInts>("variant_index");
    if (ids == nullptr)
        bundle.project_config.option<ConfigOptionStrings>("variant_id", true)->values.clear();
    if (indices == nullptr)
        bundle.project_config.option<ConfigOptionInts>("variant_index", true)->values.clear();
    if (ids != nullptr || indices != nullptr || !bundle.has_structured_nozzle_variants())
        return;

    const auto *diameters = input.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *volumes = input.option<ConfigOptionEnumsGeneric>("default_nozzle_volume_type");
    const size_t count = size_t(bundle.get_printer_extruder_count());
    if (diameters == nullptr || diameters->size() != count || count == 0 ||
        (volumes != nullptr && volumes->size() != 1 && volumes->size() != count))
        return;

    std::vector<std::string> restored_ids;
    std::vector<int> restored_indices;
    for (size_t nozzle = 0; nozzle < count; ++nozzle) {
        const auto candidates = bundle.get_nozzle_variants(nozzle);
        const int volume = volumes == nullptr ? int(nvtStandard) : volumes->get_at(nozzle);
        const NozzleVariantInfo *match = nullptr;
        for (const auto &candidate : candidates) {
            if (std::abs(candidate.nozzle_diameter - diameters->values[nozzle]) < EPSILON &&
                int(candidate.nozzle_volume_type) == volume) {
                if (match != nullptr)
                    return; // Ambiguous identities must not erase a real preset override.
                match = &candidate;
            }
        }
        if (match == nullptr)
            return;
        restored_ids.push_back(match->variant_id);
        restored_indices.push_back(match->variant_index);
    }
    bundle.project_config.option<ConfigOptionStrings>("variant_id", true)->values = std::move(restored_ids);
    bundle.project_config.option<ConfigOptionInts>("variant_index", true)->values = std::move(restored_indices);

    // Only normalize a system preset after every physical choice has been represented.
    // Custom presets retain their own base parameters and identity.
    const Preset &selected = bundle.printers.get_selected_preset();
    const auto *base = selected.config.option<ConfigOptionFloats>("nozzle_diameter");
    if (selected.is_system && selected.vendor != nullptr && selected.vendor->id == "Creality" &&
        selected.name == "Creality K3" && base != nullptr && base->size() == count) {
        bundle.printers.get_edited_preset().config.apply_only(selected.config, {"nozzle_diameter"});
        bundle.printers.update_dirty();
    }
}

namespace {

std::vector<std::vector<size_t>> project_filament_rows(const DynamicPrintConfig &config, size_t filament_count,
                                                       bool legacy_k3 = false)
{
    if (has_nozzle_type_parameters(config)) {
        const auto *owners = config.option<ConfigOptionInts>("filament_self_index");
        const auto *types = config.option<ConfigOptionStrings>("filament_nozzle_types");
        if (owners == nullptr || owners->empty() || types == nullptr || types->size() != owners->size() || filament_count == 0)
            throw ConfigurationError("Invalid type project filament row owners");
        std::vector<std::vector<size_t>> rows(filament_count);
        std::vector<std::set<std::string>> identities(filament_count);
        for (size_t row = 0; row < owners->size(); ++row) {
            const int owner = owners->values[row];
            if (owner < 1 || size_t(owner) > filament_count || types->values[row].empty() ||
                !identities[size_t(owner - 1)].insert(types->values[row]).second)
                throw ConfigurationError("Invalid or duplicate type project filament row");
            rows[size_t(owner - 1)].push_back(row);
        }
        if (std::any_of(rows.begin(), rows.end(), [](const auto &items) { return items.empty(); }))
            throw ConfigurationError("Missing type project filament rows");
        for (const std::string &key : config.keys()) {
            if (nozzle_type_parameter_storage(NozzleParameterTable::Filament, key) != NozzleTypeParameterStorage::Type)
                continue;
            const auto *values = dynamic_cast<const ConfigOptionVectorBase *>(config.option(key));
            if (values == nullptr || values->size() != owners->size())
                throw ConfigurationError("Invalid type project filament parameter rows: " + key);
        }
        return rows;
    }
    // Other project formats already use this owner field for different tables.
    // Only our structured nozzle catalog identifies a complete combined table;
    // split material configs have no machine fields and retain their local owner rows.
    const auto *catalog = config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    if (config.has("nozzle_diameter") && (catalog == nullptr || catalog->empty()))
        return {};
    const auto *owners = config.option<ConfigOptionInts>("filament_self_index");
    if (owners == nullptr || owners->empty())
        return {};
    const auto *variants = config.option<ConfigOptionStrings>("filament_extruder_variant");
    const auto *nozzles = config.option<ConfigOptionInts>("filament_nozzle_variant");
    // Older compact configs may carry the former default owner {1}. It is not a full-table marker.
    if (owners->size() == 1 && owners->values.front() == 1 &&
        (variants == nullptr || variants->size() != 1 || nozzles == nullptr || nozzles->size() != 1 || filament_count != 1))
        return {};
    if (filament_count == 0 || variants == nullptr || nozzles == nullptr ||
        variants->size() != owners->size() || nozzles->size() != owners->size())
        throw ConfigurationError("Invalid project filament table selectors");
    std::vector<std::vector<size_t>> rows(filament_count);
    std::vector<std::set<std::pair<std::string, int>>> identities(filament_count);
    for (size_t row = 0; row < owners->size(); ++row) {
        const int owner = owners->values[row];
        if (owner < 1 || size_t(owner) > filament_count || variants->values[row].empty() || nozzles->values[row] < 0)
            throw ConfigurationError("Invalid project filament table row ownership");
        if (!identities[size_t(owner - 1)].emplace(variants->values[row], nozzles->values[row]).second)
            throw ConfigurationError("Duplicate project filament specification");
        rows[size_t(owner - 1)].push_back(row);
    }
    if (std::any_of(rows.begin(), rows.end(), [](const auto &material_rows) { return material_rows.empty(); }))
        throw ConfigurationError("Missing project filament parameter table");
    for (const std::string &key : filament_options_with_variant) {
        const auto *values = dynamic_cast<const ConfigOptionVectorBase *>(config.option(key));
        // The legacy reader resolves individual settings after matching the preset and slot.
        if (values != nullptr && values->size() != 1 && values->size() != owners->size() &&
            !(legacy_k3 && can_recover_legacy_project_setting(key)))
            throw ConfigurationError("Invalid project filament parameter row count: " + key);
    }
    return rows;
}

} // namespace

bool PresetBundle::has_project_filament_table(const DynamicPrintConfig &config)
{
    const auto *diameters = config.option<ConfigOptionFloats>("filament_diameter");
    return !project_filament_rows(config, diameters == nullptr ? 1 : diameters->size()).empty();
}

namespace {

// Source rows are types, not runtime extruders: validate their values independently.
void validate_nozzle_project_values(const DynamicPrintConfig &config)
{
    for (const std::string &key : config.keys()) {
        const ConfigOption *option = config.option(key);
        const ConfigOptionDef *definition = print_config_def.get(key);
        if (definition == nullptr || option->type() != definition->type)
            throw ConfigurationError("Invalid project parameter type: " + key);
        const auto check = [&](double value) {
            if (!std::isfinite(value) || value < definition->min || value > definition->max)
                throw ConfigurationError("Project parameter out of range: " + key);
        };
        if (key == "wall_filament" || key == "sparse_infill_filament" || key == "solid_infill_filament")
            continue;
        switch (option->type()) {
        case coFloat: case coPercent: case coFloatOrPercent:
            if (!option->is_nil()) check(static_cast<const ConfigOptionFloat *>(option)->value);
            break;
        case coInt:
            if (!option->is_nil()) check(static_cast<const ConfigOptionInt *>(option)->value);
            break;
        case coFloats: case coPercents: {
            const auto *values = static_cast<const ConfigOptionVector<double> *>(option);
            for (size_t i = 0; i < values->size(); ++i) if (!values->is_nil(i)) check(values->values[i]);
            break;
        }
        case coInts: {
            const auto *values = static_cast<const ConfigOptionVector<int> *>(option);
            for (size_t i = 0; i < values->size(); ++i) if (!values->is_nil(i)) check(values->values[i]);
            break;
        }
        case coFloatsOrPercents: {
            const auto *values = static_cast<const ConfigOptionVector<FloatOrPercent> *>(option);
            for (size_t i = 0; i < values->size(); ++i) if (!values->is_nil(i)) check(values->values[i].value);
            break;
        }
        default: break;
        }
    }
}

} // namespace

bool can_recover_legacy_project_setting(const std::string &key)
{
    // Limit recovery to registered preset settings with a valid fallback. Project
    // metadata, hardware, row selectors and material assignments stay strict.
    static const auto settings = [] {
        std::set<std::string> keys;
        auto collect = [&](NozzleParameterTable table, const std::vector<std::string> &options) {
            for (const auto &name : options) {
                const auto *def = print_config_def.get(name);
                if (def && def->default_value && !is_legacy_project_metadata(name) && can_default_nozzle_project_setting(
                        table, nozzle_type_parameter_storage(table, name), name, *def->default_value))
                    keys.insert(name);
            }
        };
        collect(NozzleParameterTable::Printer, Preset::printer_options());
        collect(NozzleParameterTable::Process, Preset::print_options());
        collect(NozzleParameterTable::Filament, Preset::filament_options());
        for (const auto &name : s_project_options)
            keys.erase(name);
        for (const char *name : {"extruder", "wall_filament", "sparse_infill_filament", "solid_infill_filament",
                                 "support_filament", "support_interface_filament", "wipe_tower_filament",
                                 "printable_area", "printable_height", "bed_exclude_area"})
            keys.erase(name);
        return keys;
    }();
    return settings.count(key) != 0;
}

bool PresetBundle::is_legacy_k3_project(const DynamicPrintConfig &config)
{
    return is_k3_or_f039_model(config) && Preset::printer_technology(config) == ptFFF && !has_nozzle_type_parameters(config);
}

// The old catalog has a local variant index for each physical nozzle. A single
// empty ID / zero index in a four-head project was an unused selector.
void legacy_k3_hardware(const DynamicPrintConfig &config, std::vector<double> &diameters, std::vector<int> &flows)
{
    const auto *physical = config.option<ConfigOptionFloats>("nozzle_diameter");
    if (physical == nullptr || physical->empty())
        throw ConfigurationError("Missing legacy K3 physical nozzle diameters");
    diameters = physical->values;
    const size_t count = diameters.size();
    const auto *installed = config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type");
    if (installed == nullptr) installed = config.option<ConfigOptionEnumsGeneric>("default_nozzle_volume_type");
    if (installed != nullptr && installed->size() != 1 && installed->size() != count)
        throw ConfigurationError("Invalid legacy K3 physical nozzle flow count");
    flows.assign(count, int(nvtStandard));
    if (installed != nullptr)
        for (size_t i = 0; i < count; ++i) flows[i] = installed->get_at(i);

    const auto *selected = config.option<ConfigOptionStrings>("variant_id");
    const auto *indices = config.option<ConfigOptionInts>("variant_index");
    const auto *catalog = config.option<ConfigOptionStrings>("nozzle_variant_ids");
    if (catalog == nullptr || catalog->empty()) return;
    if (selected != nullptr && !selected->empty() && selected->size() != count &&
        !(selected->size() == 1 && selected->values.front().empty()))
        throw ConfigurationError("Invalid legacy K3 nozzle ID count");
    if (indices != nullptr && !indices->empty() && indices->size() != count &&
        !(indices->size() == 1 && indices->values.front() == 0))
        throw ConfigurationError("Invalid legacy K3 nozzle index count");
    const auto *owners = config.option<ConfigOptionInts>("nozzle_variant_extruder_ids");
    const auto *sizes = config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const auto *types = config.option<ConfigOptionEnumsGeneric>("nozzle_variant_volume_types");
    const auto *local = config.option<ConfigOptionInts>("nozzle_variant_indices");
    if (!owners || !sizes || owners->size() != catalog->size() || sizes->size() != catalog->size() ||
        (types && types->size() != catalog->size()) || (local && local->size() != catalog->size()))
        throw ConfigurationError("Invalid legacy K3 nozzle catalog");
    for (size_t nozzle = 0; nozzle < count; ++nozzle) {
        const bool by_id = selected && selected->size() == count && !selected->values[nozzle].empty();
        if (!by_id && (!indices || indices->size() != count)) continue;
        int ordinal = 0;
        bool matched = false;
        for (size_t row = 0; row < catalog->size(); ++row) {
            if (owners->values[row] != int(nozzle + 1)) continue;
            const int index = local ? local->values[row] : ordinal;
            ++ordinal;
            if (by_id ? catalog->values[row] != selected->values[nozzle] : index != indices->values[nozzle]) continue;
            if (matched) throw ConfigurationError("Ambiguous legacy K3 nozzle selection");
            diameters[nozzle] = sizes->values[row];
            if (types) flows[nozzle] = types->values[row];
            matched = true;
        }
        if (!matched) throw ConfigurationError("Unknown legacy K3 nozzle selection for head " + std::to_string(nozzle + 1));
    }
}

namespace {

std::string legacy_k3_diameter_preset(const std::string &name, const std::string &diameter)
{
    for (const std::string model : {"Creality K3", "Creality F039"}) {
        const auto pos = name.rfind(model);
        if (pos == std::string::npos || (pos != 0 && name[pos - 1] != '@')) continue;
        const std::string suffix = name.substr(pos + model.size());
        if (suffix.empty() || suffix == " 0.2 nozzle" || suffix == " 0.4 nozzle" ||
            suffix == " 0.6 nozzle" || suffix == " 0.8 nozzle")
            return name.substr(0, pos) + "Creality K3 " + diameter + " nozzle";
    }
    return name;
}

void restore_project_filament_mapping(PresetBundle &bundle, FilamentMapMode mode, bool pending)
{
    auto &project = bundle.project_config;
    auto &mapping = project.option<ConfigOptionInts>("filament_map")->values;
    std::vector<size_t> unassigned;
    const auto &printer = bundle.printers.get_edited_preset().config;
    const bool independent = has_independent_nozzle_mapping(printer);
    const auto *targets = project.option<ConfigOptionStrings>("filament_diameter_map");
    const auto *replacements = project.option<ConfigOptionBools>("filament_replacement_pending");
    if (replacements && !replacements->empty() && replacements->size() != mapping.size())
        throw ConfigurationError("Invalid project replacement count");
    if (mode == fmmManual) {
        for (size_t slot = 0; slot < mapping.size(); ++slot) {
            if (mapping[slot] != 0)
                continue;
            if (!independent) {
                unassigned.push_back(slot);
            } else if (!multi_nozzle_diameter_mode_enabled(project) && targets && slot < targets->size() &&
                       !targets->values[slot].empty() && !nozzle_source_same_diameter(
                           targets->values[slot], nozzle_source_string(printer, "printer_variant"))) {
                // Older typed projects retained the original diameter while
                // waiting for the user to accept a different local diameter.
                auto &flags = project.option<ConfigOptionBools>("filament_replacement_pending", true)->values;
                flags.resize(mapping.size(), false);
                flags[slot] = true;
            }
        }
    }
    bundle.m_pending_filament_mapping_mode = mode;
    bundle.m_project_filament_mapping_pending = !independent && (pending || !unassigned.empty());
    bundle.m_preserve_project_filament_mapping = !bundle.m_project_filament_mapping_pending;
    bundle.revalidate_nozzle_printer_switch_mapping();

    // Only unresolved positions need to be persisted as an editable zero.
    if (independent && bundle.m_project_filament_mapping_pending) {
        bundle.m_pending_filament_mapping_mode = fmmManual;
        project.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode", true)->value = fmmManual;
    }
    if (!unassigned.empty()) {
        for (size_t slot : unassigned)
            mapping[slot] = 0;
        project.option<ConfigOptionInts>("filament_map_2", true)->values = build_filament_map_2(mapping);
    }
}

} // namespace

bool PresetBundle::restore_legacy_k3_project(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                            const std::vector<Preset*> &presets, Model *model)
{
    auto prepared = prepare_legacy_k3_project(path, config, version, presets, model, {});
    if (!prepared) return false;
    *this = *prepared;
    return true;
}

std::unique_ptr<PresetBundle> PresetBundle::prepare_legacy_k3_project(const std::string &path,
    const DynamicPrintConfig &config, Semver version, const std::vector<Preset*> &presets, Model *model,
    const LegacyK3ConflictResolver &resolve, LegacyProjectRecovery *recovery) const
{
    if (!is_legacy_k3_project(config)) return nullptr;
    const auto *names = config.option<ConfigOptionStrings>("filament_settings_id");
    const auto *ids = config.option<ConfigOptionStrings>("filament_ids");
    if (names == nullptr || names->empty() || (ids != nullptr && ids->size() != names->size()))
        throw ConfigurationError("Invalid legacy K3 material identities");
    const size_t count = names->size();
    validate_filament_constraint_cardinality(config, count);
    const auto rows = project_filament_rows(config, count, true);
    std::vector<double> diameters;
    std::vector<int> flows;
    legacy_k3_hardware(config, diameters, flows);
    const bool mixed_hardware = std::any_of(diameters.begin(), diameters.end(), [&](double d) {
        return std::abs(d - diameters.front()) >= EPSILON;
    });
    const bool multi = multi_nozzle_diameter_mode_enabled(config) || mixed_hardware;
    const std::string base = multi ? "0.4" : nozzle_source_diameter_text(diameters.front());
    const auto *parents = config.option<ConfigOptionStrings>("inherits_group");
    if (parents && !parents->empty() && parents->size() != count + 2)
        throw ConfigurationError("Invalid legacy K3 preset inheritance group");
    std::map<std::pair<Preset::Type, std::string>, const Preset *> archived;
    for (const Preset *preset : presets)
        if (preset == nullptr || !archived.emplace(std::make_pair(preset->type, preset->name), preset).second)
            throw ConfigurationError("Missing or duplicate legacy K3 embedded preset");

    auto result = std::make_unique<PresetBundle>(*this);
    auto &prepared = *result;
    prepared.reset_project_embedded_presets();
    auto &project = prepared.project_config;
    project.clear();
    project.apply_only(FullPrintConfig::defaults(), s_project_options);
    project.apply_only(config, s_project_options);
    project.erase("filament_replacement_pending");
    project.set_key_value("multi_nozzle_diameter_mode", new ConfigOptionBool(multi));
    // Typed projects store the installed specification on the printer itself.
    project.option<ConfigOptionStrings>("variant_id", true)->values = {""};
    project.option<ConfigOptionInts>("variant_index", true)->values = {0};
    const auto *old_map = config.option<ConfigOptionInts>("filament_map");
    const bool has_map = old_map && !old_map->empty();
    if (has_map && old_map->size() != count)
        throw ConfigurationError("Invalid legacy K3 filament_map count");
    auto &mapping = project.option<ConfigOptionInts>("filament_map", true)->values;
    if (!has_map) mapping = build_legacy_filament_map(count, diameters.size());
    for (int head : mapping)
        if (head < 0 || size_t(head) > diameters.size()) throw ConfigurationError("Invalid legacy K3 filament_map position");
    auto &targets = project.option<ConfigOptionStrings>("filament_diameter_map", true)->values;
    const auto *saved_targets = config.option<ConfigOptionStrings>("filament_diameter_map");
    if (saved_targets && !saved_targets->empty() && saved_targets->size() != count &&
        !(saved_targets->size() == 1 && saved_targets->values.front().empty()))
        throw ConfigurationError("Invalid legacy K3 filament_diameter_map count");
    targets.resize(count);
    auto &volumes = project.option<ConfigOptionInts>("filament_volume_map", true)->values;
    const auto *saved_flows = config.option<ConfigOptionInts>("filament_volume_map");
    if (saved_flows && !saved_flows->empty() && saved_flows->size() != count)
        throw ConfigurationError("Invalid legacy K3 filament_volume_map count");
    volumes.resize(count, int(nvtStandard));
    for (size_t slot = 0; slot < count; ++slot) {
        // The 0.4 multi-diameter base is a preset source, not a material
        // selection. Missing IDs on mixed hardware require independent evidence.
        if (!multi || targets[slot].empty()) {
            if (mapping[slot] > 0)
                targets[slot] = nozzle_source_diameter_text(diameters[mapping[slot] - 1]);
            else if (!mixed_hardware)
                targets[slot] = nozzle_source_diameter_text(diameters.front());
        }
        if ((!saved_flows || saved_flows->empty()) && mapping[slot] > 0)
            volumes[slot] = flows[mapping[slot] - 1];
    }

    // A detached preset supplies its own values first. The project aggregate is
    // the final snapshot and may contain edits made since that preset was saved.
    DynamicPrintConfig hardware;
    hardware.set_key_value("nozzle_diameter", new ConfigOptionFloats(diameters));
    hardware.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values = flows;
    hardware.option<ConfigOptionEnumsGeneric>("default_nozzle_volume_type", true)->values = flows;
    if (auto *drives = config.option("extruder_type")) hardware.set_key_value("extruder_type", drives->clone());
    auto restore = [&](PresetCollection &collection, NozzleParameterTable table, const std::string &old_name,
                       const std::string &diameter, size_t slot, std::map<std::string, DynamicPrintConfig> &edits) {
        const auto it = archived.find({collection.type(), old_name});
        const Preset *embedded = it == archived.end() ? nullptr : it->second;
        const size_t group = table == NozzleParameterTable::Printer ? count + 1 : table == NozzleParameterTable::Process ? 0 : slot + 1;
        std::string parent = embedded ? embedded->inherits() : std::string();
        if (parent.empty() && parents && !parents->empty()) parent = parents->values[group];
        const std::string revised = legacy_k3_diameter_preset(old_name, diameter);
        const Preset *baseline = collection.find_preset_baseline(revised);
        // An earlier slot may already have installed this custom preset with
        // its own project overrides. Missing cells must inherit from the parent.
        if (table == NozzleParameterTable::Filament && baseline && baseline->is_project_embedded)
            baseline = nullptr;
        const bool custom = (baseline == nullptr || !has_nozzle_type_parameters(baseline->config)) && revised == old_name;
        if (baseline == nullptr || !has_nozzle_type_parameters(baseline->config))
            baseline = collection.find_preset_baseline(legacy_k3_diameter_preset(parent, diameter));
        const std::string machine = "Creality K3 " + diameter + " nozzle";
        if ((!baseline || !has_nozzle_type_parameters(baseline->config)) && table == NozzleParameterTable::Printer)
            baseline = collection.find_preset_baseline(machine);
        // Detached F039 materials can have only a placeholder name. Defer these
        // slots until all named recipes are available, preserving object indices.
        if (table == NozzleParameterTable::Filament && (old_name.empty() || old_name == "(.3mf)") &&
            parent.empty() && (!ids || ids->values[slot].empty()) &&
            (!baseline || !has_nozzle_type_parameters(baseline->config)))
            return std::string{};
        if ((!baseline || !has_nozzle_type_parameters(baseline->config)) && table == NozzleParameterTable::Filament && ids) {
            for (const Preset &recipe : collection.get_presets()) {
                const auto *machines = recipe.config.option<ConfigOptionStrings>("compatible_printers");
                if (!recipe.is_system || recipe.filament_id != ids->values[slot] || !has_nozzle_type_parameters(recipe.config) ||
                    !machines || std::find(machines->values.begin(), machines->values.end(), machine) == machines->values.end()) continue;
                if (baseline && has_nozzle_type_parameters(baseline->config))
                    throw ConfigurationError("Ambiguous legacy K3 material recipe: " + old_name);
                baseline = &recipe;
            }
        }
        if (old_name.empty() || !baseline || !has_nozzle_type_parameters(baseline->config))
            throw ConfigurationError("Missing K3 " + diameter + " nozzle preset for: " + old_name);
        std::string name = custom ? old_name : baseline->name;
        DynamicPrintConfig values = baseline->config;
        if (table == NozzleParameterTable::Printer) {
            const auto *physical = values.option<ConfigOptionFloats>("nozzle_diameter");
            if (physical == nullptr || physical->size() != diameters.size()) throw ConfigurationError("Invalid legacy K3 physical nozzle count");
            values.apply(hardware);
            hardware = values;
        }
        const std::vector<size_t> material_rows = rows.empty() ? std::vector<size_t>{slot} : rows[slot];
        if (embedded)
            apply_legacy_k3_preset_values(values, embedded->config, table, config, hardware, slot, material_rows, multi,
                                          LegacyK3PresetSource::EmbeddedPreset, recovery);
        apply_legacy_k3_preset_values(values, config, table, config, hardware, slot, material_rows, multi,
                                      LegacyK3PresetSource::ProjectAggregate, recovery);
        if (table == NozzleParameterTable::Printer) {
            // Some legacy machine profiles contain process settings (such as the
            // temperature wait). The typed project keeps their edits on the process.
            for (const auto &key : Preset::print_options())
                if (!collection.default_preset().config.has(key)) values.erase(key);
            if (!values.has("compatible_printers"))
                values.set_key_value("compatible_printers", new ConfigOptionStrings());
            // The editor reads these options even when no host is configured.
            // Match the native loader by keeping local empty defaults in memory.
            for (const char *key : project_connection_options)
                if (const auto *value = collection.default_preset().config.option(key))
                    values.set_key_value(key, value->clone());
            hardware = values;
        }
        if (table == NozzleParameterTable::Filament) {
            validate_filament_constraint_cardinality(values, 1);
            auto previous = edits.find(name);
            if (previous != edits.end()) {
                auto diff = previous->second.diff(values);
                for (const char *key : {"filament_settings_id", "inherits", "filament_colour", "filament_multi_colour",
                                        "filament_colour_type", "default_filament_colour"})
                    diff.erase(std::remove(diff.begin(), diff.end(), key), diff.end());
                if (diff.empty()) return name;
                name += " (slot " + std::to_string(slot + 1) + ")";
            }
        }
        if (name != baseline->name) {
            const Preset *existing = collection.find_preset_baseline(name);
            if (existing != nullptr) throw ConfigurationError("Conflicting legacy K3 preset name: " + name);
            const std::string alias = baseline->alias;
            const std::string material_id = ids && table == NozzleParameterTable::Filament ? ids->values[slot] : baseline->filament_id;
            values.set_key_value("inherits", new ConfigOptionString(baseline->name));
            Preset &local = collection.load_preset(path, name, values, false, version);
            local.is_project_embedded = true;
            local.is_external = true;
            local.is_system = false;
            local.alias = alias;
            local.filament_id = material_id;
        }
        const char *id = table == NozzleParameterTable::Printer ? "printer_settings_id" :
                         table == NozzleParameterTable::Process ? "print_settings_id" : "filament_settings_id";
        if (table == NozzleParameterTable::Filament) values.set_key_value(id, new ConfigOptionStrings({name}));
        else values.set_key_value(id, new ConfigOptionString(name));
        validate_nozzle_type_parameter_table(values, table, &hardware);
        edits[name] = std::move(values);
        collection.find_preset_baseline(name)->is_visible = true;
        return name;
    };
    const auto select = [](PresetCollection &collection, const std::string &name, const auto &edits) {
        if (!collection.select_preset_by_name_strict(name))
            throw ConfigurationError("Cannot select migrated K3 preset: " + name);
        collection.get_edited_preset().config = edits.at(name);
        collection.update_dirty();
    };
    const auto printer_name = restore(prepared.printers, NozzleParameterTable::Printer, nozzle_source_string(config, "printer_settings_id"),
                                      base, 0, prepared.m_nozzle_printer_edits);
    select(prepared.printers, printer_name, prepared.m_nozzle_printer_edits);
    prepared.m_project_nozzle_printer = printer_name;
    const auto process_name = restore(prepared.prints, NozzleParameterTable::Process, nozzle_source_string(config, "print_settings_id"),
                                      base, 0, prepared.m_nozzle_process_edits);
    select(prepared.prints, process_name, prepared.m_nozzle_process_edits);
    prepared.filament_presets.resize(count);
    for (size_t slot = 0; slot < count; ++slot)
        prepared.filament_presets[slot] = restore(prepared.filaments, NozzleParameterTable::Filament, names->values[slot],
                                                  targets[slot].empty() ? base : targets[slot], slot, prepared.m_nozzle_filament_edits);
    const auto *types = config.option<ConfigOptionStrings>("filament_type");
    for (size_t slot = 0; slot < count; ++slot) {
        auto &name = prepared.filament_presets[slot];
        if (!name.empty()) continue;
        if (types && types->size() == count && !types->values[slot].empty()) {
            for (size_t other = 0; other < count; ++other) {
                if (!prepared.filament_presets[other].empty() && types->values[other] == types->values[slot] &&
                    targets[other] == targets[slot] && volumes[other] == volumes[slot]) {
                    name = prepared.filament_presets[other];
                    break;
                }
            }
        }
        if (name.empty()) throw ConfigurationError("No matching legacy K3 material for slot " + std::to_string(slot + 1));
        if (recovery) recovery->skip("filament_settings_id", slot + 1);
    }
    select(prepared.filaments, prepared.filament_presets.front(), prepared.m_nozzle_filament_edits);

    auto &colors = project.option<ConfigOptionStrings>("filament_colour", true)->values;
    if (!config.has("filament_colour")) colors.resize(count, colors.empty() ? "#FFFFFF" : colors.front());
    if (colors.size() != count) throw ConfigurationError("Invalid legacy K3 filament_colour count");
    if (!config.has("filament_multi_colour"))
        project.option<ConfigOptionStrings>("filament_multi_colour", true)->values = colors;
    if (!config.has("filament_colour_type"))
        project.option<ConfigOptionStrings>("filament_colour_type", true)->values.assign(count, "1");
    const auto mode = project.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode")->value;
    if (mode < fmmAutoForSaving || mode > fmmManual) throw ConfigurationError("Invalid legacy K3 grouping mode");
    const bool pending = !has_map || (mode != fmmManual && std::find(mapping.begin(), mapping.end(), 0) != mapping.end());
    restore_project_filament_mapping(prepared, mode, pending);
    if (recovery) {
        auto skipped = recovery->skipped.find("filament_map");
        if (skipped != recovery->skipped.end() && !skipped->second.empty()) {
            for (size_t slot = 0; slot < mapping.size(); ++slot)
                if (mapping[slot] > 0)
                    skipped->second.erase(slot + 1);
            if (skipped->second.empty())
                recovery->skipped.erase(skipped);
        }
    }
    prepared.update_multi_material_filament_presets();
    validate_nozzle_project_values(prepared.full_config(ConfigPurpose::Project));
    prepared.physical_printers.unselect_printer();
    if (model != nullptr)
        migrate_legacy_k3_model_process(*model, config, hardware, prepared.prints.get_edited_preset().config, multi, resolve, recovery);
    return result;
}

std::unique_ptr<PresetBundle> PresetBundle::prepare_foreign_nozzle_project(const DynamicPrintConfig &source,
    const DynamicPrintConfig &target, std::vector<size_t> &unresolved_slots) const
{
    const std::string printer_name = nozzle_source_string(target, "printer_settings_id");
    auto result = std::make_unique<PresetBundle>(*this);
    PresetBundle &prepared = *result;
    const bool keep_multi = printer_name == printers.get_selected_preset_name() && multi_nozzle_diameter_mode_enabled(project_config);
    prepared.reset_project_embedded_presets();
    prepared.select_nozzle_type_preset(prepared.printers, printer_name, prepared.m_nozzle_printer_edits);
    const Preset &printer = prepared.printers.get_edited_preset();
    if (!has_nozzle_type_parameters(printer.config))
        throw ConfigurationError("Expected a type-based target printer: " + printer_name);
    const auto *nozzles = printer.config.option<ConfigOptionFloats>("nozzle_diameter");
    if (nozzles == nullptr || nozzles->empty())
        throw ConfigurationError("The target printer has no installed nozzle");
    const auto &installed = nozzles->values;
    const std::string base = nozzle_source_string(printer.config, "printer_variant");
    const bool mixed_hardware = std::any_of(installed.begin(), installed.end(), [&](double diameter) {
        return std::abs(diameter - installed.front()) >= EPSILON;
    });
    const bool multi = nozzle_preset_capabilities(printer.config).restore_multi(keep_multi || mixed_hardware);
    auto &project = prepared.project_config;
    project.clear();
    project.apply_only(FullPrintConfig::defaults(), s_project_options);
    project.apply_only(source, {"mixed_filament_definitions", "mixed_filament_gradient_mode",
                                "mixed_filament_height_lower_bound", "mixed_filament_height_upper_bound"});
    project.option<ConfigOptionBool>("multi_nozzle_diameter_mode", true)->value = multi;

    std::string process_name = nozzle_source_string(target, "print_settings_id");
    if (process_name.empty()) process_name = nozzle_source_string(printer.config, "default_print_profile");
    prepared.select_nozzle_type_preset(prepared.prints, process_name, prepared.m_nozzle_process_edits);
    auto &process = prepared.prints.get_edited_preset().config;
    // The GUI supplies only translated process overrides. Never copy source printer/material settings into a preset.
    for (const auto &key : target.keys())
        if (process.has(key) && key != "print_settings_id" && key != "printer_settings_id" && key != "filament_settings_id")
            process.set_key_value(key, target.option(key)->clone());
    prepared.prints.update_dirty();

    const auto *colors = source.option<ConfigOptionStrings>("filament_colour");
    const auto *names = source.option<ConfigOptionStrings>("filament_settings_id");
    const size_t count = std::max<size_t>({1, colors ? colors->size() : 0, names ? names->size() : 0});
    auto &palette = project.option<ConfigOptionStrings>("filament_colour", true)->values;
    if (colors) palette = colors->values;
    palette.resize(count, "#FFFFFF");
    project.option<ConfigOptionStrings>("filament_multi_colour", true)->values = palette;
    project.option<ConfigOptionStrings>("filament_colour_type", true)->values.assign(count, "1");
    prepared.ams_multi_color_filment.assign(count, {});

    const auto *kinds = source.option<ConfigOptionStrings>("filament_type");
    const auto *widths = source.option<ConfigOptionFloats>("filament_diameter");
    const auto *requested = source.option<ConfigOptionStrings>("filament_diameter_map");
    const auto *defaults = printer.config.option<ConfigOptionStrings>("default_filament_profile");
    const auto text_at = [](const ConfigOptionStrings *values, size_t slot) {
        return values && slot < values->size() ? values->values[slot] : std::string();
    };
    const auto matches_printer = [&](const Preset *preset) {
        return preset && !preset->is_default && has_nozzle_type_parameters(preset->config) &&
               prepared.evaluate_preset_compatibility(*preset, printer, &prepared.prints.get_edited_preset()).is_compatible();
    };
    const Preset *fallback = prepared.filaments.find_preset(text_at(defaults, 0));
    std::map<std::string, const Preset *> by_kind;
    if (matches_printer(fallback)) by_kind[text_at(fallback->config.option<ConfigOptionStrings>("filament_type"), 0)] = fallback;
    else fallback = nullptr;
    // Prefer the machine default, followed by an authored material of the same family.
    for (const Preset &preset : prepared.filaments.get_presets()) {
        const std::string kind = text_at(preset.config.option<ConfigOptionStrings>("filament_type"), 0);
        if (!kind.empty() && !by_kind.count(kind) && preset.is_system && matches_printer(&preset)) {
            by_kind.emplace(kind, &preset);
            if (!fallback) fallback = &preset;
        }
    }
    if (!fallback) throw ConfigurationError("No local material for the target printer: " + printer_name);
    prepared.filament_presets.resize(count);
    auto &targets = project.option<ConfigOptionStrings>("filament_diameter_map", true)->values;
    auto &flows = project.option<ConfigOptionInts>("filament_volume_map", true)->values;
    auto &mapping = project.option<ConfigOptionInts>("filament_map", true)->values;
    targets.resize(count);
    flows.assign(count, int(nvtStandard));
    mapping.assign(count, 0);
    std::vector<bool> confirm(count, false);
    for (size_t slot = 0; slot < count; ++slot) {
        const std::string kind = text_at(kinds, slot);
        const std::string source_name = text_at(names, slot);
        const Preset *material = prepared.filaments.find_preset(source_name);
        if (!matches_printer(material)) {
            const auto match = by_kind.find(kind);
            material = match != by_kind.end() ? match->second : fallback;
            // A family match alone does not identify the hardness of a flexible material.
            confirm[slot] = kind == "TPU" || match == by_kind.end();
        }
        prepared.filament_presets[slot] = material->name;
        const auto *local_widths = material->config.option<ConfigOptionFloats>("filament_diameter");
        if (widths && slot < widths->size() && local_widths && !local_widths->empty() &&
            std::abs(widths->values[slot] - local_widths->values.front()) >= EPSILON)
            confirm[slot] = true;
        const std::string diameter = text_at(requested, slot);
        targets[slot] = diameter.empty() || diameter == "unresolved" ? base : diameter;
        if (diameter == "unresolved" || (!multi && !nozzle_source_same_diameter(targets[slot], base)))
            confirm[slot] = true;
        if (multi) {
            const double target_diameter = nozzle_source_diameter(targets[slot]);
            for (const auto &choice : prepared.get_filament_nozzle_variant_choices(slot)) {
                if (choice.availability == FilamentNozzleAvailability::Available &&
                    std::abs(choice.variant.nozzle_diameter - target_diameter) < EPSILON) {
                    flows[slot] = int(choice.variant.nozzle_volume_type);
                    break;
                }
            }
        }
    }
    // Align each material with the target's own per-diameter recipe and parameter rows.
    prepared.synchronize_nozzle_type_preset_sources_impl(false);
    prepared.select_nozzle_type_preset(prepared.filaments, prepared.filament_presets.front(), prepared.m_nozzle_filament_edits);
    prepared.initialize_project_filament_mapping();
    prepared.revalidate_nozzle_printer_switch_mapping();
    std::vector<size_t> pending;
    for (size_t slot = 0; slot < count; ++slot) {
        if (confirm[slot] || mapping[slot] == 0) {
            mapping[slot] = 0;
            const std::string diameter = text_at(requested, slot);
            if (!diameter.empty() && diameter != "unresolved") targets[slot] = diameter;
            pending.push_back(slot);
        }
    }
    project.option<ConfigOptionInts>("filament_map_2", true)->values = build_filament_map_2(mapping);
    if (std::any_of(confirm.begin(), confirm.end(), [](bool flag) { return flag; }))
        project.option<ConfigOptionBools>("filament_replacement_pending", true)->values.assign(confirm.begin(), confirm.end());
    prepared.m_project_filament_mapping_pending = !pending.empty();
    prepared.m_preserve_project_filament_mapping = pending.empty();
    prepared.m_pending_filament_mapping_mode = fmmManual;
    prepared.sync_project_filament_mapping_mode();
    prepared.update_multi_material_filament_presets();
    validate_nozzle_project_values(prepared.full_config(ConfigPurpose::Project));
    prepared.physical_printers.unselect_printer();
    unresolved_slots = std::move(pending);
    return result;
}

void PresetBundle::load_nozzle_type_project_config(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                                  const PresetBundle &system_rows)
{
    const auto *names = config.option<ConfigOptionStrings>("filament_settings_id");
    const auto *ids = config.option<ConfigOptionStrings>("filament_ids");
    const auto *colours = config.option<ConfigOptionStrings>("filament_colour");
    if (names == nullptr || names->empty() || ids == nullptr || ids->size() != names->size() ||
        colours == nullptr || colours->size() != names->size())
        throw ConfigurationError("Invalid project material identities");
    const size_t count = names->size();
    const auto rows = project_filament_rows(config, count);
    for (const char *key : {"printer_extruder_id", "print_extruder_id", "printer_nozzle_variant",
                           "print_nozzle_variant", "filament_nozzle_variant", "process_variant_source_indices",
                           "printer_extruder_variant", "print_extruder_variant", "filament_extruder_variant"})
        if (config.has(key)) throw ConfigurationError(std::string("Unexpected runtime or legacy project field: ") + key);
    for (const char *key : {"multi_nozzle_diameter_mode", "filament_diameter_map", "filament_map", "filament_volume_map"})
        if (!config.has(key)) throw ConfigurationError(std::string("Missing nozzle project state: ") + key);
    for (const char *key : {"filament_map", "filament_volume_map"}) {
        const auto *values = config.option<ConfigOptionInts>(key);
        if (values == nullptr || values->size() != count)
            throw ConfigurationError(std::string("Invalid nozzle project state cardinality: ") + key);
    }
    validate_nozzle_type_parameter_state(config, count);
    validate_filament_constraint_cardinality(config, count);
    validate_nozzle_project_values(config);
    const auto project_source = [&](Preset::Type type, const std::string &name) -> const Preset& {
        const auto found = m_nozzle_project_sources.find(std::make_pair(type, name));
        if (name.empty() || found == m_nozzle_project_sources.end())
            throw ConfigurationError("Missing embedded project source: " + name);
        return found->second;
    };
    const auto split_source = [&](PresetCollection &collection, NozzleParameterTable table, size_t slot,
                                  const Preset &info) {
        DynamicPrintConfig source;
        DynamicPrintConfig defaults = collection.default_preset().config;
        prepare_nozzle_type_parameter_defaults(defaults, table, &config);
        for (const std::string &key : defaults.keys()) {
            if (is_nozzle_project_source_metadata(key))
                continue;
            if (is_project_connection_option(key)) {
                // Do not restore connection values, even from an older project
                // that included them. Match the portable-project save policy.
                source.set_key_value(key, defaults.option(key)->clone());
                continue;
            }
            const ConfigOption *value = config.option(key);
            const auto storage = nozzle_type_parameter_storage(table, key);
            if (value == nullptr) {
                const ConfigOptionDef *definition = print_config_def.get(key);
                const ConfigOption &preset_default = *defaults.option(key);
                const bool defaultable = can_default_nozzle_project_setting(table, storage, key, preset_default);
                // The aggregate owns saved edits. An archived baseline alone cannot recover them.
                if ((defaultable && !info.config.has(key)) || (definition != nullptr && definition->default_when_missing_from_project)) {
                    source.set_key_value(key, preset_default.clone());
                    continue;
                }
                if (defaultable || storage == NozzleTypeParameterStorage::Common || storage == NozzleTypeParameterStorage::Physical)
                    throw ConfigurationError("Missing complete project parameter: " + key);
                continue;
            }
            std::unique_ptr<ConfigOption> selected(value->clone());
            if (table == NozzleParameterTable::Filament) {
                if (const auto *vector = dynamic_cast<const ConfigOptionVectorBase *>(value)) {
                    auto *destination = static_cast<ConfigOptionVectorBase *>(selected.get());
                    if (key == "filament_nozzle_types" || storage == NozzleTypeParameterStorage::Type) {
                        destination->resize(rows[slot].size());
                        for (size_t i = 0; i < rows[slot].size(); ++i)
                            destination->set_at(vector, i, rows[slot][i]);
                    } else {
                        // Older 3MF projects stored one outer-wall cooling flag for all materials.
                        const bool shared_flag = key == "dont_slow_down_outer_wall" && vector->size() == 1;
                        if (!shared_flag && vector->size() != count)
                            throw ConfigurationError("Invalid project material common parameter: " + key);
                        destination->resize(1);
                        destination->set_at(vector, 0, shared_flag ? 0 : slot);
                    }
                }
            }
            source.set_key_value(key, selected.release());
        }
        for (const char *key : {"compatible_printers", "compatible_prints"}) {
            if (std::string(key) == "compatible_prints" && table != NozzleParameterTable::Filament) continue;
            const auto *values = info.config.option<ConfigOptionStrings>(key);
            if (values == nullptr && table != NozzleParameterTable::Printer)
                throw ConfigurationError(std::string("Missing embedded preset compatibility: ") + key);
            source.set_key_value(key, values == nullptr ? new ConfigOptionStrings() : values->clone());
        }
        const size_t group_index = table == NozzleParameterTable::Printer ? count + 1 :
                                   table == NozzleParameterTable::Process ? 0 : slot + 1;
        const auto group = [&](const char *from, const char *to, size_t index, size_t size) {
            const auto *values = config.option<ConfigOptionStrings>(from);
            if (values != nullptr && !values->empty() && values->size() != size)
                throw ConfigurationError(std::string("Invalid project preset metadata: ") + from);
            source.set_key_value(to, new ConfigOptionString(values == nullptr || values->empty() ? "" : values->values[index]));
        };
        group("inherits_group", "inherits", group_index, count + 2);
        if (table != NozzleParameterTable::Printer)
            group("compatible_machine_expression_group", "compatible_printers_condition", group_index, count + 1);
        if (table == NozzleParameterTable::Filament)
            group("compatible_process_expression_group", "compatible_prints_condition", slot, count);
        return source;
    };
    const auto install = [&](PresetCollection &collection, std::map<std::string, DynamicPrintConfig> &edits,
                             const Preset &info, DynamicPrintConfig source) {
        const std::string &name = info.name;
        Preset *preset = collection.find_preset_baseline(name);
        if (preset != nullptr && info.type == Preset::TYPE_FILAMENT &&
            !can_reuse_nozzle_project_filament(*preset, info, filaments) &&
            !(preset->is_project_embedded && same_nozzle_project_filament_baseline(*preset, info, filaments)))
            throw ConfigurationError("Conflicting project material source: " + name);
        if (preset != nullptr && !has_nozzle_type_parameters(preset->config))
            throw ConfigurationError("Project preset conflicts with another parameter format: " + name);
        const auto table = info.type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                           info.type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
        append_system_nozzle_rows(system_rows, info, source, table);
        if (preset == nullptr) {
            DynamicPrintConfig baseline = info.config;
            complete_nozzle_project_preset(baseline, collection, table);
            preset = &collection.load_preset(path, name, std::move(baseline), false, version);
            preset->is_external = true;
            preset->is_project_embedded = true;
            preset->is_system = false;
            preset->vendor = nullptr;
            preset->alias = info.alias;
            preset->filament_id = info.filament_id;
        }
        // The archive stores the parent in inherits_group, outside the flattened
        // preset. Discarding printer edits must retain its vendor identity.
        if (table == NozzleParameterTable::Printer && preset->is_project_embedded)
            preset->config.opt_string("inherits", true) = source.opt_string("inherits");
        preset->is_visible = true;
        edits[name] = std::move(source);
    };
    const auto *printer_id = config.option<ConfigOptionString>("printer_settings_id");
    const auto *process_id = config.option<ConfigOptionString>("print_settings_id");
    if (printer_id == nullptr || process_id == nullptr)
        throw ConfigurationError("Missing project machine or process identity");
    const std::string printer_name = printer_id->value;
    const std::string process_name = process_id->value;
    const Preset &printer_source = project_source(Preset::TYPE_PRINTER, printer_name);
    const Preset &process_source = project_source(Preset::TYPE_PRINT, process_name);
    DynamicPrintConfig printer = split_source(printers, NozzleParameterTable::Printer, 0, printer_source);
    // The installed flow is project hardware state, separate from the printer preset's default flow.
    if (const ConfigOption *flows = config.option("nozzle_volume_type"))
        printer.set_key_value("nozzle_volume_type", flows->clone());
    DynamicPrintConfig process = split_source(prints, NozzleParameterTable::Process, 0, process_source);
    validate_nozzle_type_parameter_table(printer, NozzleParameterTable::Printer);
    validate_nozzle_type_parameter_table(process, NozzleParameterTable::Process, &printer);
    install(printers, m_nozzle_printer_edits, printer_source, std::move(printer));
    install(prints, m_nozzle_process_edits, process_source, std::move(process));
    // Import does not snapshot the previous project's selected presets.
    const auto select = [](PresetCollection &collection, const std::string &name,
                           const std::map<std::string, DynamicPrintConfig> &edits) {
        collection.select_preset_by_name(name, true);
        if (collection.get_selected_preset_name() != name)
            throw ConfigurationError("Cannot restore project preset: " + name);
        collection.get_edited_preset().config = edits.at(name);
        collection.update_dirty();
    };
    select(printers, printer_name, m_nozzle_printer_edits);
    m_project_nozzle_printer = printer_name;
    select(prints, process_name, m_nozzle_process_edits);
    validate_installed_nozzle_type_rows(printers.get_edited_preset().config, prints.get_edited_preset().config);
    std::map<std::string, DynamicPrintConfig> loaded_materials;
    for (size_t slot = 0; slot < count; ++slot) {
        const Preset &info = project_source(Preset::TYPE_FILAMENT, names->values[slot]);
        if (info.filament_id != ids->values[slot])
            throw ConfigurationError("Project material identity does not match its table owner");
        DynamicPrintConfig material = split_source(filaments, NozzleParameterTable::Filament, slot, info);
        validate_nozzle_type_parameter_table(material, NozzleParameterTable::Filament, &printers.get_edited_preset().config);
        validate_filament_constraint_cardinality(material, 1);
        auto previous = loaded_materials.find(names->values[slot]);
        if (previous != loaded_materials.end()) {
            auto differences = previous->second.diff(material);
            for (const char *key : {"filament_colour", "filament_multi_colour", "filament_colour_type", "default_filament_colour"})
                differences.erase(std::remove(differences.begin(), differences.end(), key), differences.end());
            if (previous->second.keys() != material.keys() || !differences.empty())
                throw ConfigurationError("Conflicting project parameter values for material: " + names->values[slot]);
        } else {
            loaded_materials.emplace(names->values[slot], material);
            install(filaments, m_nozzle_filament_edits, info, std::move(material));
        }
    }
    filament_presets = names->values;
    // Editor focus is session UI state. Start on a material actually used by this project.
    select(filaments, filament_presets.front(), m_nozzle_filament_edits);
    project_config.clear();
    project_config.apply_only(FullPrintConfig::defaults(), s_project_options);
    project_config.apply_only(config, s_project_options);
    const auto *mapping_mode = project_config.option<ConfigOptionEnum<FilamentMapMode>>("filament_map_mode");
    if (mapping_mode == nullptr || mapping_mode->value < fmmAutoForSaving || mapping_mode->value > fmmManual)
        throw ConfigurationError("Invalid project grouping mode");
    restore_project_filament_mapping(*this, mapping_mode->value, false);
    m_nozzle_printer_switch_states.clear();
    m_extruder_mode_drafts.clear();
    m_single_nozzle_printer.clear();
    m_single_nozzle_process.clear();
    m_multi_nozzle_printer.clear();
    m_multi_nozzle_process.clear();
    invalidate_nozzle_mode_selection_snapshots();
    // The copied bundle still has compatibility flags from the previous printer.
    update_compatible(PresetSelectCompatibleType::Never);
    full_config(ConfigPurpose::Project);
    physical_printers.unselect_printer();
}

// Load a config file from a boost property_tree. This is a private method called from load_config_file.
// is_external == false on if called from ConfigWizard
void PresetBundle::load_config_file_config(const std::string &name_or_path, bool is_external, DynamicPrintConfig &&config, Semver file_version, 
    bool selected, bool is_custom_defined, bool isCreality3mf)
{
    if (is_external && has_nozzle_type_parameters(config)) {
        PresetBundle prepared(*this);
        prepared.load_nozzle_type_project_config(name_or_path, config, file_version, *this);
        prepared.m_nozzle_printer_switch_states.clear();
        *this = prepared;
        return;
    }
    if (is_external)
        migrate_preset_references(config);
    PrinterTechnology printer_technology = Preset::printer_technology(config);

    auto clear_compatible_printers = [](DynamicPrintConfig& config){
        ConfigOption *opt_compatible = config.optptr("compatible_printers");
        if (opt_compatible != nullptr) {
            assert(opt_compatible->type() == coStrings);
            if (opt_compatible->type() == coStrings)
                static_cast<ConfigOptionStrings*>(opt_compatible)->values.clear();
        }
    };
    clear_compatible_printers(config);

#if 0
    size_t num_extruders = (printer_technology == ptFFF) ?
        std::min(config.option<ConfigOptionFloats>("nozzle_diameter"  )->values.size(),
                 config.option<ConfigOptionFloats>("filament_diameter")->values.size()) :
		// 1 SLA material
        1;
#else
    // BBS: use filament_colour insteadof filament_settings_id, filament_settings_id sometimes is not generated
    size_t num_filaments = config.option<ConfigOptionStrings>("filament_colour")->size();
#endif
    if (printer_technology == ptFFF)
        validate_filament_constraint_cardinality(config, num_filaments);
    const auto complete_filament_rows = printer_technology == ptFFF ?
        project_filament_rows(config, num_filaments) : std::vector<std::vector<size_t>>{};

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": , name_or_path %1%, is_external %2%, num_filaments %3%") % name_or_path % is_external % num_filaments;
    // Make a copy of the "compatible_machine_expression_group" and "inherits_group" vectors, which
    // accumulate values over all presets (print, filaments, printers).
    // These values will be distributed into their particular presets when loading.
    std::vector<std::string> compatible_printers_condition_values   = std::move(config.option<ConfigOptionStrings>("compatible_machine_expression_group", true)->values);
    std::vector<std::string> compatible_prints_condition_values     = std::move(config.option<ConfigOptionStrings>("compatible_process_expression_group",   true)->values);
    std::vector<std::string> inherits_values                        = std::move(config.option<ConfigOptionStrings>("inherits_group", true)->values);
    std::vector<std::string> filament_ids                           = std::move(config.option<ConfigOptionStrings>("filament_ids", true)->values);
    std::vector<std::string> print_compatible_printers              = std::move(config.option<ConfigOptionStrings>("print_compatible_printers", true)->values);
    std::vector<std::string> different_values                       = std::move(config.option<ConfigOptionStrings>("different_settings_to_system", true)->values);
    std::string &compatible_printers_condition  = Preset::compatible_printers_condition(config);
    std::string &compatible_prints_condition    = Preset::compatible_prints_condition(config);
    std::string &inherits                       = Preset::inherits(config);
    compatible_printers_condition_values.resize(num_filaments + 2, std::string());
    compatible_prints_condition_values.resize(num_filaments, std::string());
    inherits_values.resize(num_filaments + 2, std::string());
    different_values.resize(num_filaments + 2, std::string());
    filament_ids.resize(num_filaments, std::string());
    // The "default_filament_profile" will be later extracted into the printer profile.
	switch (printer_technology) {
	case ptFFF:
		config.option<ConfigOptionString>("default_print_profile", true);
        config.option<ConfigOptionStrings>("default_filament_profile", true);
		break;
	case ptSLA:
		config.option<ConfigOptionString>("default_sla_print_profile", true);
		config.option<ConfigOptionString>("default_sla_material_profile", true);
		break;
    default: break;
	}

    // 1) Create a name from the file name.
    // Keep the suffix (.ini, .gcode, .amf, .3mf etc) to differentiate it from the normal profiles.
    std::string name = is_external ? boost::filesystem::path(name_or_path).filename().string() : name_or_path;

    // 2) If the loading succeeded, split and load the config into print / filament / printer settings.
    // First load the print and printer presets.

	auto load_preset =
		[&config, &inherits, &inherits_values,
         &compatible_printers_condition, &compatible_printers_condition_values,
         &compatible_prints_condition, &compatible_prints_condition_values,
         is_external, &name, &name_or_path, file_version, selected, is_custom_defined]
		(PresetCollection &presets, size_t idx, const std::string &key, const std::set<std::string> &different_keys, std::string filament_id) {
		// Split the "compatible_printers_condition" and "inherits" values one by one from a single vector to the print & printer profiles.
		inherits = inherits_values[idx];
		compatible_printers_condition = compatible_printers_condition_values[idx];
        if (idx > 0 && idx - 1 < compatible_prints_condition_values.size())
            compatible_prints_condition = compatible_prints_condition_values[idx - 1];
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": , name %1%, is_external %2%, inherits %3%")%name %is_external %inherits;
		if (is_external)
			presets.load_external_preset(name_or_path, name, config.opt_string(key, true), config, different_keys, PresetCollection::LoadAndSelect::Always, file_version, filament_id);
		else
            presets.load_preset(presets.path_from_name(name, inherits.empty()), name, config, selected, file_version, is_custom_defined).save(nullptr);
	};

    switch (Preset::printer_technology(config)) {
    case ptFFF:
    {
        //BBS: add different settings logic
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load print preset from print_settings_id");
        std::vector<std::string> print_different_keys_vector;
        std::string print_different_settings = different_values[0];
        Slic3r::unescape_strings_cstyle(print_different_settings, print_different_keys_vector);
        std::set<std::string> print_different_keys_set(print_different_keys_vector.begin(), print_different_keys_vector.end());
        print_different_keys_set.insert(ignore_settings_list.begin(), ignore_settings_list.end());
        if (!print_compatible_printers.empty()) {
            ConfigOptionStrings* compatible_printers = config.option<ConfigOptionStrings>("compatible_printers", true);
            compatible_printers->values = print_compatible_printers;
        }

        load_preset(this->prints, 0, "print_settings_id", print_different_keys_set, std::string());

        //clear compatible printers
        clear_compatible_printers(config);

        std::vector<std::string> printer_different_keys_vector;
        std::string printer_different_settings = different_values[num_filaments + 1];
        Slic3r::unescape_strings_cstyle(printer_different_settings, printer_different_keys_vector);
        std::set<std::string> printer_different_keys_set(printer_different_keys_vector.begin(), printer_different_keys_vector.end());
        printer_different_keys_set.insert(ignore_settings_list.begin(), ignore_settings_list.end());
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load printer preset from printer_settings_id");
        load_preset(this->printers, num_filaments + 1, "printer_settings_id", printer_different_keys_set, std::string());
                    Preset& printer_preset = this->printers.get_edited_preset();
        if (!isCreality3mf) {
            ConfigOptionString* printer_settings_id = config.opt<ConfigOptionString>("printer_settings_id");
            if (printer_settings_id != nullptr) {
                std::string ssPrinter = printer_settings_id->value;
                std::string inherits  = "";
                for (auto item : printers.get_presets()) {
                    if (item.is_user() && item.name == ssPrinter) {
                        inherits = item.inherits();
                        break;
                    }
                }
                
                if (!inherits.empty()) {
                    ConfigOptionString inherits_opt(inherits);
                    printer_preset.config.optptr("inherits", true)->set(&inherits_opt);
                }
            }
        }

        // 3) Now load the filaments. If there are multiple filament presets, split them and load them.
        auto old_filament_profile_names = config.option<ConfigOptionStrings>("filament_settings_id", true);
        old_filament_profile_names->values.resize(num_filaments, std::string());

        if (num_filaments <= 1) {
            // Split the "compatible_printers_condition" and "inherits" from the cummulative vectors to separate filament presets.
            inherits                      = inherits_values[1];
            compatible_printers_condition = compatible_printers_condition_values.size()>1?compatible_printers_condition_values[1]:"";
			compatible_prints_condition   = compatible_prints_condition_values.size()>0?compatible_prints_condition_values.front():"";
			Preset                *loaded = nullptr;

            //BBS: add different settings logic
            std::vector<std::string> filament_different_keys_vector;
            std::string filament_different_settings = different_values[1];
            Slic3r::unescape_strings_cstyle(filament_different_settings, filament_different_keys_vector);
            std::set<std::string> filament_different_keys_set(filament_different_keys_vector.begin(), filament_different_keys_vector.end());
            filament_different_keys_set.insert(ignore_settings_list.begin(), ignore_settings_list.end());

            std::string filament_id = filament_ids.size()>0?filament_ids[0]:"";
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load single filament preset from filament_settings_id");
            if (is_external)
            {
                const std::string old_filament_profile_name = old_filament_profile_names->values.size()>0?old_filament_profile_names->values.front():"";
                loaded = this->filaments.load_external_preset(name_or_path, name, old_filament_profile_name, config, filament_different_keys_set, PresetCollection::LoadAndSelect::Always, file_version, filament_id).first;
            }  
            else {
                // called from Config Wizard.
				loaded= &this->filaments.load_preset(this->filaments.path_from_name(name, inherits.empty()), name, config, true, file_version, is_custom_defined);
				loaded->save(nullptr);
			}
            this->filament_presets.clear();
			this->filament_presets.emplace_back(loaded->name);
        } else {
            assert(is_external);
            // Split the filament presets, load each of them separately.
            std::vector<DynamicPrintConfig> configs(num_filaments, this->filaments.default_preset().config);
            // loop through options and scatter them into configs.
            for (const t_config_option_key &key : this->filaments.default_preset().config.keys()) {
                if (key == "filament_nozzle_types")
                    continue; // Type-based projects use load_nozzle_type_project_config.
                const ConfigOption *other_opt = config.option(key);
                if (other_opt == nullptr) {
                    // Do not let split defaults hide a missing project field from inheritance.
                    if (std::find(filament_constraint_keys().begin(), filament_constraint_keys().end(), key) != filament_constraint_keys().end())
                        for (auto &cfg : configs)
                            cfg.erase(key);
                    continue;
                }
                if (!complete_filament_rows.empty() && filament_options_with_variant.count(key) != 0) {
                    const auto *source = dynamic_cast<const ConfigOptionVectorBase *>(other_opt);
                    if (source == nullptr)
                        throw ConfigurationError("Invalid project filament parameter: " + key);
                    for (size_t i = 0; i < configs.size(); ++i) {
                        auto *destination = static_cast<ConfigOptionVectorBase *>(configs[i].option(key));
                        destination->resize(complete_filament_rows[i].size());
                        for (size_t row = 0; row < complete_filament_rows[i].size(); ++row)
                            destination->set_at(source, row, source->size() == 1 ? 0 : complete_filament_rows[i][row]);
                    }
                    continue;
                }
                if (other_opt->is_scalar()) {
                    for (size_t i = 0; i < configs.size(); ++ i)
                        configs[i].option(key, false)->set(other_opt);
                }
                else if (key != "compatible_printers" && key != "compatible_prints") {
                    for (size_t i = 0; i < configs.size(); ++i)
                        static_cast<ConfigOptionVectorBase*>(configs[i].option(key, false))->set_at(other_opt, 0, i);
                }
            }
            if (!complete_filament_rows.empty()) {
                for (size_t i = 0; i < configs.size(); ++i) {
                    configs[i].set_key_value("filament_self_index", new ConfigOptionInts(
                        std::vector<int>(complete_filament_rows[i].size(), 1)));
                    validate_filament_variant_table(configs[i]);
                }
            }
            // Load the configs into this->filaments and make them active.
            this->filament_presets = std::vector<std::string>(configs.size());
            std::vector<std::set<std::string>> filament_different_keys(configs.size());
            std::vector<size_t> equivalent_filament(configs.size());
            for (size_t i = 0; i < equivalent_filament.size(); ++i)
                equivalent_filament[i] = i;

            auto getInheritsValue = [this, &print_compatible_printers](const std::string& inherits_value) -> std::string {
                size_t pos = inherits_value.find("@");
                if (pos == std::string::npos) {
                    return inherits_value;
                }
                std::string printer = inherits_value.substr(pos + 1, inherits_value.length() - pos - 1);
                boost::trim(printer);
                printer = printers.canonical_preset_name(printer);

                if (std::find(print_compatible_printers.begin(), print_compatible_printers.end(), printer) != print_compatible_printers.end()) {
                    return inherits_value;
                }
                return "";
            };

            // Prepare every split config before looking for duplicates. Project slot colours are
            // intentionally not part of filament preset identity: two slots may use the same
            // tuned preset while retaining different colours in project_config.
            for (size_t i = 0; i < configs.size(); ++i) {
                DynamicPrintConfig &cfg = configs[i];
                cfg.opt_string("compatible_printers_condition", true) = compatible_printers_condition_values[i + 1];
                cfg.opt_string("compatible_prints_condition", true) = compatible_prints_condition_values[i];
                cfg.opt_string("inherits", true) = getInheritsValue(inherits_values[i + 1]);

                std::vector<std::string> different_keys;
                Slic3r::unescape_strings_cstyle(different_values[i + 1], different_keys);
                filament_different_keys[i].insert(different_keys.begin(), different_keys.end());
                filament_different_keys[i].insert(ignore_settings_list.begin(), ignore_settings_list.end());
            }

            auto same_filament_preset = [](const DynamicPrintConfig &lhs, const DynamicPrintConfig &rhs) {
                t_config_option_keys diff = lhs.diff(rhs);
                for (const char *key : {"filament_colour", "filament_multi_colour",
                                        "filament_colour_type", "default_filament_colour",
                                        "filament_settings_id"})
                    diff.erase(std::remove(diff.begin(), diff.end(), key), diff.end());
                return diff.empty();
            };
            for (size_t i = 0; i < configs.size(); ++i) {
                for (size_t j = 0; j < i; ++j) {
                    if (old_filament_profile_names->values[i] != old_filament_profile_names->values[j] ||
                        filament_ids[i] != filament_ids[j] ||
                        filament_different_keys[i] != filament_different_keys[j] ||
                        !same_filament_preset(configs[i], configs[j]))
                        continue;
                    equivalent_filament[i] = equivalent_filament[j];
                    break;
                }
            }
            // To avoid incorrect selection of the first filament preset (means a value of Preset->m_idx_selected)
            // in a case when next added preset take a place of previosly selected preset,
            // we should add presets from last to first
            bool any_modified = false;
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load multiple filament preset from filament_settings_id");
            for (int i = (int)configs.size()-1; i >= 0; i--) {
                if (equivalent_filament[i] != size_t(i))
                    continue;
                DynamicPrintConfig &cfg = configs[i];
                std::string filament_id = filament_ids[i];

                // Load all filament presets, but only select the first one in the preset dialog.
                auto [loaded, modified] = this->filaments.load_external_preset(name_or_path, name,
                    (i < int(old_filament_profile_names->values.size())) ? old_filament_profile_names->values[i] : "",
                    std::move(cfg),
                    filament_different_keys[i],
                    i == 0 ?
                        PresetCollection::LoadAndSelect::Always :
                    any_modified ?
                        PresetCollection::LoadAndSelect::Never :
                        PresetCollection::LoadAndSelect::OnlyIfModified,
                    file_version,
                    filament_id);
                any_modified |= modified;
                for (size_t slot = 0; slot < equivalent_filament.size(); ++slot)
                    if (equivalent_filament[slot] == size_t(i))
                        this->filament_presets[slot] = loaded->name;
            }
        }

        // 4) Load the project config values (the per extruder wipe matrix etc).
        this->project_config.apply_only(config, s_project_options);
        if (is_external)
            migrate_legacy_k3_nozzle_selection(*this, config);

        // Missing project-owned definitions must clear any previous project's
        // edited-preset fallback. Full project open replaces both families.
        {
            const ConfigOptionString *mixed_opt = config.option<ConfigOptionString>("mixed_filament_definitions");
            if (!mixed_opt || mixed_opt->value.empty()) {
                if (ConfigOptionString *project_opt = this->project_config.option<ConfigOptionString>("mixed_filament_definitions"))
                    project_opt->value.clear();
                if (ConfigOptionString *print_opt = this->prints.get_edited_preset().config.option<ConfigOptionString>("mixed_filament_definitions"))
                    print_opt->value.clear();
            }
            const ConfigOptionString *texture_opt = config.option<ConfigOptionString>("texture_mapping_definitions");
            if (!texture_opt || texture_opt->value.empty()) {
                if (ConfigOptionString *project_opt = this->project_config.option<ConfigOptionString>("texture_mapping_definitions"))
                    project_opt->value.clear();
                if (ConfigOptionString *print_opt = this->prints.get_edited_preset().config.option<ConfigOptionString>("texture_mapping_definitions"))
                    print_opt->value.clear();
            }
            if (const ConfigOptionString *preview_opt = config.option<ConfigOptionString>("texture_mapping_global_settings");
                preview_opt == nullptr || preview_opt->value.empty()) {
                if (ConfigOptionString *project_opt = this->project_config.option<ConfigOptionString>("texture_mapping_global_settings"))
                    project_opt->value.clear();
            }
        }
        load_texture_mapping_global_settings(*this);

        break;
    }
    case ptSLA:
    {
        /*std::set<std::string> different_keys_set;
        load_preset(this->sla_prints, 0, "sla_print_settings_id", different_keys_set);
        load_preset(this->sla_materials, 1, "sla_material_settings_id", different_keys_set);
        load_preset(this->printers, 2, "printer_settings_id", different_keys_set);*/
        break;
    }
    default:
        break;
    }

	this->update_compatible(PresetSelectCompatibleType::Never);
    this->update_multi_material_filament_presets();

    //BBS
    //const std::string &physical_printer = config.option<ConfigOptionString>("physical_printer_settings_id", true)->value;
    const std::string physical_printer;
    if (this->printers.get_edited_preset().is_external || physical_printer.empty()) {
        this->physical_printers.unselect_printer();
    } else {
        // Activate the physical printer profile if possible.
        PhysicalPrinter *pp = this->physical_printers.find_printer(physical_printer, true);
        if (pp != nullptr && std::find(pp->preset_names.begin(), pp->preset_names.end(), this->printers.get_edited_preset().name) != pp->preset_names.end())
            this->physical_printers.select_printer(pp->name, this->printers.get_edited_preset().name);
        else
            this->physical_printers.unselect_printer();
    }
    //BBS: add config related logs
    if (is_external)
        m_nozzle_printer_switch_states.clear();
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": finished");
}

// Load the active configuration of a config bundle from a boost property_tree. This is a private method called from load_config_file.
/*ConfigSubstitutions PresetBundle::load_config_file_config_bundle(
    const std::string &path, const boost::property_tree::ptree &tree, ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    // 1) Load the config bundle into a temp data.
    PresetBundle tmp_bundle;
    // Load the config bundle, but don't save the loaded presets to user profile directory, as only the presets marked as active in the loaded preset bundle
    // will be loaded into the master PresetBundle and activated.
    auto [presets_substitutions, presets_imported] = tmp_bundle.load_configbundle(path, {}, compatibility_rule);
    UNUSED(presets_imported);

    std::string bundle_name = std::string(" - ") + boost::filesystem::path(path).filename().string();

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": enter, bundle_name %1%")%bundle_name;
    // 2) Extract active configs from the config bundle, copy them and activate them in this bundle.
    ConfigSubstitutions config_substitutions;
    auto load_one = [&path, &bundle_name, &presets_substitutions = presets_substitutions, &config_substitutions](
            PresetCollection &collection_dst, PresetCollection &collection_src, const std::string &preset_name_src, bool activate) -> std::string {
        // If there are substitutions reported for this preset, move them to config_substitutions.
        if (auto it = std::find_if(presets_substitutions.begin(), presets_substitutions.end(), [&preset_name_src](const PresetConfigSubstitutions& subs){ return subs.preset_name == preset_name_src; });
            it != presets_substitutions.end() && ! it->substitutions.empty())
            append(config_substitutions, std::move(it->substitutions));
        Preset *preset_src = collection_src.find_preset(preset_name_src, false);
        Preset *preset_dst = collection_dst.find_preset(preset_name_src, false);
        assert(preset_src != nullptr);
        std::string preset_name_dst;
        if (preset_dst != nullptr && preset_dst->is_default) {
            // No need to copy a default preset, it always exists in collection_dst.
            if (activate)
                collection_dst.select_preset(0);
            return preset_name_src;
        } else if (preset_dst != nullptr && preset_src->config == preset_dst->config) {
            // Don't save as the config exists in the current bundle and its content is the same.
            return preset_name_src;
        } else {
            // Generate a new unique name.
            preset_name_dst = preset_name_src + bundle_name;
            Preset *preset_dup = nullptr;
            for (size_t i = 1; (preset_dup = collection_dst.find_preset(preset_name_dst, false)) != nullptr; ++ i) {
                if (preset_src->config == preset_dup->config)
                    // The preset has been already copied into collection_dst.
                    return preset_name_dst;
                // Try to generate another name.
                char buf[64];
                sprintf(buf, " (%d)", (int)i);
                preset_name_dst = preset_name_src + buf + bundle_name;
            }
        }
        assert(! preset_name_dst.empty());
        // Save preset_src->config into collection_dst under preset_name_dst.
        // The "compatible_printers" field should not have been exported into a config.ini or a G-code anyway,
        // but some of the alpha versions of Slic3r did.
        ConfigOption *opt_compatible = preset_src->config.optptr("compatible_printers");
        if (opt_compatible != nullptr) {
            assert(opt_compatible->type() == coStrings);
            if (opt_compatible->type() == coStrings)
                static_cast<ConfigOptionStrings*>(opt_compatible)->values.clear();
        }
        (collection_dst.type() == Preset::TYPE_FILAMENT ?
            collection_dst.load_preset(path, preset_name_dst, preset_src->config, activate) :
            // Only move the source config for non filament profiles, as single filament profile may be referenced multiple times.
            collection_dst.load_preset(path, preset_name_dst, std::move(preset_src->config), activate))
            .is_external = true;
        return preset_name_dst;
    };
    load_one(this->prints,        tmp_bundle.prints,        tmp_bundle.prints       .get_selected_preset_name(), true);
    load_one(this->sla_prints,    tmp_bundle.sla_prints,    tmp_bundle.sla_prints   .get_selected_preset_name(), true);
    load_one(this->filaments,     tmp_bundle.filaments,     tmp_bundle.filaments    .get_selected_preset_name(), true);
    load_one(this->sla_materials, tmp_bundle.sla_materials, tmp_bundle.sla_materials.get_selected_preset_name(), true);
    load_one(this->printers,      tmp_bundle.printers,      tmp_bundle.printers     .get_selected_preset_name(), true);
    this->update_multi_material_filament_presets();
    for (size_t i = 1; i < std::min(tmp_bundle.filament_presets.size(), this->filament_presets.size()); ++ i)
        this->filament_presets[i] = load_one(this->filaments, tmp_bundle.filaments, tmp_bundle.filament_presets[i], false);

    this->update_compatible(PresetSelectCompatibleType::Never);

    sort_remove_duplicates(config_substitutions);

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": finished, got %1% substitutions")%config_substitutions.size();
    return config_substitutions;
}*/

// Process the Config Bundle loaded as a Boost property tree.
// For each print, filament and printer preset (group defined by group_name), apply the inherited presets.
// The presets starting with '*' are considered non-terminal and they are
// removed through the flattening process by this function.
// This function will never fail, but it will produce error messages through boost::log.
// system_profiles will not be flattened, and they will be kept inside the "inherits" field
/*static void flatten_configbundle_hierarchy(boost::property_tree::ptree &tree, const std::string &group_name, const std::vector<std::string> &system_profiles)
{
    namespace pt = boost::property_tree;

    // 1) For the group given by group_name, initialize the presets.
    struct Prst {
        Prst(const std::string &name, pt::ptree *node) : name(name), node(node) {}
        // Name of this preset. If the name starts with '*', it is an intermediate preset,
        // which will not make it into the result.
        const std::string           name;
        // Link to the source boost property tree node, owned by tree.
        pt::ptree                  *node;
        // Link to the presets, from which this preset inherits.
        std::vector<Prst*>          inherits;
        // Link to the presets, for which this preset is a direct parent.
        std::vector<Prst*>          parent_of;
        // When running the Kahn's Topological sorting algorithm, this counter is decreased from inherits.size() to zero.
        // A cycle is indicated, if the number does not drop to zero after the Kahn's algorithm finishes.
        size_t                      num_incoming_edges_left = 0;
        // Sorting by the name, to be used when inserted into std::set.
        bool operator==(const Prst &rhs) const { return this->name == rhs.name; }
        bool operator< (const Prst &rhs) const { return this->name < rhs.name; }
    };
    // Find the presets, store them into a std::map, addressed by their names.
    std::set<Prst> presets;
    std::string group_name_preset = group_name + ":";
    for (auto &section : tree)
        if (boost::starts_with(section.first, group_name_preset) && section.first.size() > group_name_preset.size())
            presets.emplace(section.first.substr(group_name_preset.size()), &section.second);
    // Fill in the "inherits" and "parent_of" members, report invalid inheritance fields.
    for (const Prst &prst : presets) {
        // Parse the list of comma separated values, possibly enclosed in quotes.
        std::vector<std::string> inherits_names;
        std::vector<std::string> inherits_system;
        if (Slic3r::unescape_strings_cstyle(prst.node->get<std::string>("inherits", ""), inherits_names)) {
            // Resolve the inheritance by name.
            std::vector<Prst*> &inherits_nodes = const_cast<Prst&>(prst).inherits;
            for (const std::string &node_name : inherits_names) {
                auto it_system = std::lower_bound(system_profiles.begin(), system_profiles.end(), node_name);
                if (it_system != system_profiles.end() && *it_system == node_name) {
                    // Loading a user config budnle, this preset is derived from a system profile.
                    inherits_system.emplace_back(node_name);
                } else {
                    auto it = presets.find(Prst(node_name, nullptr));
                    if (it == presets.end())
                        BOOST_LOG_TRIVIAL(error) << "flatten_configbundle_hierarchy: The preset " << prst.name << " inherits an unknown preset \"" << node_name << "\"";
                    else {
                        inherits_nodes.emplace_back(const_cast<Prst*>(&(*it)));
                        inherits_nodes.back()->parent_of.emplace_back(const_cast<Prst*>(&prst));
                    }
                }
            }
        } else {
            BOOST_LOG_TRIVIAL(error) << "flatten_configbundle_hierarchy: The preset " << prst.name << " has an invalid \"inherits\" field";
        }
        // Remove the "inherits" key, it has no meaning outside of the config bundle.
        const_cast<pt::ptree*>(prst.node)->erase("inherits");
        if (! inherits_system.empty()) {
            // Loaded a user config bundle, where a profile inherits a system profile.
			// User profile should be derived from a single system profile only.
			assert(inherits_system.size() == 1);
			if (inherits_system.size() > 1)
				BOOST_LOG_TRIVIAL(error) << "flatten_configbundle_hierarchy: The preset " << prst.name << " inherits from more than single system preset";
			prst.node->put("inherits", Slic3r::escape_string_cstyle(inherits_system.front()));
        }
    }

    // 2) Create a linear ordering for the directed acyclic graph of preset inheritance.
    // https://en.wikipedia.org/wiki/Topological_sorting
    // Kahn's algorithm.
    std::vector<Prst*> sorted;
    {
        // Initialize S with the set of all nodes with no incoming edge.
        std::deque<Prst*> S;
        for (const Prst &prst : presets)
            if (prst.inherits.empty())
                S.emplace_back(const_cast<Prst*>(&prst));
            else
                const_cast<Prst*>(&prst)->num_incoming_edges_left = prst.inherits.size();
        while (! S.empty()) {
            Prst *n = S.front();
            S.pop_front();
            sorted.emplace_back(n);
            for (Prst *m : n->parent_of) {
                assert(m->num_incoming_edges_left > 0);
                if (-- m->num_incoming_edges_left == 0) {
                    // We have visited all parents of m.
                    S.emplace_back(m);
                }
            }
        }
        if (sorted.size() < presets.size()) {
            for (const Prst &prst : presets)
                if (prst.num_incoming_edges_left)
                    BOOST_LOG_TRIVIAL(error) << "flatten_configbundle_hierarchy: The preset " << prst.name << " has cyclic dependencies";
        }
    }

    // Apply the dependencies in their topological ordering.
    for (Prst *prst : sorted) {
        // Merge the preset nodes in their order of application.
        // Iterate in a reverse order, so the last change will be placed first in merged.
        for (auto it_inherits = prst->inherits.rbegin(); it_inherits != prst->inherits.rend(); ++ it_inherits)
            for (auto it = (*it_inherits)->node->begin(); it != (*it_inherits)->node->end(); ++ it)
				if (it->first == "renamed_from") {
            		// Don't inherit "renamed_from" flag, it does not make sense. The "renamed_from" flag only makes sense for a concrete preset.
            		if (boost::starts_with((*it_inherits)->name, "*"))
			            BOOST_LOG_TRIVIAL(error) << boost::format("Nonpublic intermediate preset %1% contains a \"renamed_from\" field, which is ignored") % (*it_inherits)->name;
				} else if (prst->node->find(it->first) == prst->node->not_found())
                    prst->node->add_child(it->first, it->second);
    }

    // Remove the "internal" presets from the ptree. These presets are marked with '*'.
    group_name_preset += '*';
    for (auto it_section = tree.begin(); it_section != tree.end(); ) {
        if (boost::starts_with(it_section->first, group_name_preset) && it_section->first.size() > group_name_preset.size())
            // Remove the "internal" preset from the ptree.
            it_section = tree.erase(it_section);
        else
            // Keep the preset.
            ++ it_section;
    }
}*/

// preset_bundle is set when loading user config bundles, which must not overwrite the system profiles.
/*static void flatten_configbundle_hierarchy(boost::property_tree::ptree &tree, const PresetBundle *preset_bundle)
{
    flatten_configbundle_hierarchy(tree, "print",           preset_bundle ? preset_bundle->prints.system_preset_names()        : std::vector<std::string>());
    flatten_configbundle_hierarchy(tree, "filament",        preset_bundle ? preset_bundle->filaments.system_preset_names()     : std::vector<std::string>());
    flatten_configbundle_hierarchy(tree, "sla_print",       preset_bundle ? preset_bundle->sla_prints.system_preset_names()    : std::vector<std::string>());
    flatten_configbundle_hierarchy(tree, "sla_material",    preset_bundle ? preset_bundle->sla_materials.system_preset_names() : std::vector<std::string>());
    flatten_configbundle_hierarchy(tree, "printer",         preset_bundle ? preset_bundle->printers.system_preset_names()      : std::vector<std::string>());
}*/

// Load a config bundle file, into presets and store the loaded presets into separate files
// of the local configuration directory.
/*std::pair<PresetsConfigSubstitutions, size_t> PresetBundle::load_configbundle(
    const std::string &path, LoadConfigBundleAttributes flags, ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    // Enable substitutions for user config bundle, throw an exception when loading a system profile.
    ConfigSubstitutionContext  substitution_context { compatibility_rule };
    PresetsConfigSubstitutions substitutions;

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, path %1%, compatibility_rule %2%")%path.c_str()%compatibility_rule;
    if (flags.has(LoadConfigBundleAttribute::ResetUserProfile) || flags.has(LoadConfigBundleAttribute::LoadSystem))
        // Reset this bundle, delete user profile files if SaveImported.
        this->reset(flags.has(LoadConfigBundleAttribute::SaveImported));

    // 1) Read the complete config file into a boost::property_tree.
    namespace pt = boost::property_tree;
    pt::ptree tree;
    boost::nowide::ifstream ifs(path);
    try {
        pt::read_ini(ifs, tree);
    } catch (const boost::property_tree::ini_parser::ini_parser_error &err) {
        throw Slic3r::RuntimeError(format("Failed loading config bundle \"%1%\"\nError: \"%2%\" at line %3%", path, err.message(), err.line()).c_str());
    }

    const VendorProfile *vendor_profile = nullptr;
    if (flags.has(LoadConfigBundleAttribute::LoadSystem) || flags.has(LoadConfigBundleAttribute::LoadVendorOnly)) {
        auto vp = VendorProfile::from_ini(tree, path);
        if (vp.models.size() == 0) {
            BOOST_LOG_TRIVIAL(error) << boost::format("Vendor bundle: `%1%`: No printer model defined.") % path;
            return std::make_pair(PresetsConfigSubstitutions{}, 0);
        } else if (vp.num_variants() == 0) {
            BOOST_LOG_TRIVIAL(error) << boost::format("Vendor bundle: `%1%`: No printer variant defined") % path;
            return std::make_pair(PresetsConfigSubstitutions{}, 0);
        }
        vendor_profile = &this->vendors.insert({vp.id, vp}).first->second;
    }

    //BBS: add config related logs
    if (vendor_profile)
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", loaded vendor profile, name %1%, id %2%, version %3%")%vendor_profile->name%vendor_profile->id%vendor_profile->config_version.to_string();

    if (flags.has(LoadConfigBundleAttribute::LoadVendorOnly))
        return std::make_pair(PresetsConfigSubstitutions{}, 0);

    // 1.5) Flatten the config bundle by applying the inheritance rules. Internal profiles (with names starting with '*') are removed.
    // If loading a user config bundle, do not flatten with the system profiles, but keep the "inherits" flag intact.
    flatten_configbundle_hierarchy(tree, flags.has(LoadConfigBundleAttribute::LoadSystem) ? nullptr : this);

    // 2) Parse the property_tree, extract the active preset names and the profiles, save them into local config files.
    // Parse the obsolete preset names, to be deleted when upgrading from the old configuration structure.
    std::vector<std::string> loaded_prints;
    std::vector<std::string> loaded_filaments;
    std::vector<std::string> loaded_sla_prints;
    std::vector<std::string> loaded_sla_materials;
    std::vector<std::string> loaded_printers;
    std::vector<std::string> loaded_physical_printers;
    std::string              active_print;
    std::vector<std::string> active_filaments;
    std::string              active_sla_print;
    std::string              active_sla_material;
    std::string              active_printer;
    std::string              active_physical_printer;
    size_t                   presets_loaded = 0;
    size_t                   ph_printers_loaded = 0;

    for (const auto &section : tree) {
        PresetCollection         *presets = nullptr;
        std::string               preset_name;
        PhysicalPrinterCollection *ph_printers = nullptr;
        std::string               ph_printer_name;
        if (boost::starts_with(section.first, "print:")) {
            presets = &this->prints;
            preset_name = section.first.substr(6);
        } else if (boost::starts_with(section.first, "filament:")) {
            presets = &this->filaments;
            preset_name = section.first.substr(9);
        } else if (boost::starts_with(section.first, "sla_print:")) {
            presets = &this->sla_prints;
            preset_name = section.first.substr(10);
        } else if (boost::starts_with(section.first, "sla_material:")) {
            presets = &this->sla_materials;
            preset_name = section.first.substr(13);
        } else if (boost::starts_with(section.first, "printer:")) {
            presets = &this->printers;
            preset_name = section.first.substr(8);
        } else if (boost::starts_with(section.first, "physical_printer:")) {
            ph_printers = &this->physical_printers;
            ph_printer_name = section.first.substr(17);
        } else if (section.first == "presets") {
            // Load the names of the active presets.
            for (auto &kvp : section.second) {
                if (kvp.first == "print") {
                    active_print = kvp.second.data();
                } else if (boost::starts_with(kvp.first, "filament")) {
                    int idx = 0;
                    if (kvp.first == "filament" || sscanf(kvp.first.c_str(), "filament_%d", &idx) == 1) {
                        if (int(active_filaments.size()) <= idx)
                            active_filaments.resize(idx + 1, std::string());
                        active_filaments[idx] = kvp.second.data();
                    }
                } else if (kvp.first == "sla_print") {
                    active_sla_print = kvp.second.data();
                } else if (kvp.first == "sla_material") {
                    active_sla_material = kvp.second.data();
                } else if (kvp.first == "printer") {
                    active_printer = kvp.second.data();
                } else if (kvp.first == "physical_printer") {
                    active_physical_printer = kvp.second.data();
                }
            }
        } else if (section.first == "obsolete_presets") {
            // Parse the names of obsolete presets. These presets will be deleted from user's
            // profile directory on installation of this vendor preset.
            for (auto &kvp : section.second) {
                std::vector<std::string> *dst = nullptr;
                if (kvp.first == "print")
                    dst = &this->obsolete_presets.prints;
                else if (kvp.first == "filament")
                    dst = &this->obsolete_presets.filaments;
                else if (kvp.first == "sla_print")
                    dst = &this->obsolete_presets.sla_prints;
                else if (kvp.first == "sla_material")
                    dst = &this->obsolete_presets.sla_materials;
                else if (kvp.first == "printer")
                    dst = &this->obsolete_presets.printers;
                if (dst)
                    unescape_strings_cstyle(kvp.second.data(), *dst);
            }
        } else if (section.first == "settings") {
#ifdef SUPPORT_AUTO_CENTER
            // Load the settings.
            for (auto &kvp : section.second) {
                if (kvp.first == "autocenter") {
                }
            }
#endif
        } else
            // Ignore an unknown section.
            continue;
        if (presets != nullptr) {
            // Load the print, filament or printer preset.
            const DynamicPrintConfig *default_config = nullptr;
            DynamicPrintConfig        config;
            std::string 			  alias_name;
            std::vector<std::string>  renamed_from;
            try {
                auto parse_config_section = [&section, &alias_name, &renamed_from, &substitution_context, &path](DynamicPrintConfig &config) {
                    substitution_context.substitutions.clear();
                    for (auto &kvp : section.second) {
                    	if (kvp.first == "alias")
                    		alias_name = kvp.second.data();
                    	else if (kvp.first == "renamed_from") {
                    		if (! unescape_strings_cstyle(kvp.second.data(), renamed_from)) {
    			                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The preset \"" <<
    			                    section.first << "\" contains invalid \"renamed_from\" key, which is being ignored.";
                       		}
                    	}
                        // Throws on parsing error. For system presets, no substituion is being done, but an exception is thrown.
                        config.set_deserialize(kvp.first, kvp.second.data(), substitution_context);
                    }
                };
                if (presets == &this->printers) {
                    // Select the default config based on the printer_technology field extracted from kvp.
                    DynamicPrintConfig config_src;
                    parse_config_section(config_src);
                    default_config = &presets->default_preset_for(config_src).config;
                    config = *default_config;
                    config.apply(config_src);
                } else {
                    default_config = &presets->default_preset().config;
                    config = *default_config;
                    parse_config_section(config);
                }
            } catch (const ConfigurationError &e) {
                throw ConfigurationError(format("Invalid configuration bundle \"%1%\", section [%2%]: ", path, section.first) + e.what());
            }
            Preset::normalize(config);
            // Report configuration fields, which are misplaced into a wrong group.
            std::string incorrect_keys = Preset::remove_invalid_keys(config, *default_config);
            if (! incorrect_keys.empty())
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    section.first << "\" contains the following incorrect keys: " << incorrect_keys << ", which were removed";
            if (flags.has(LoadConfigBundleAttribute::LoadSystem) && presets == &printers) {
                // Filter out printer presets, which are not mentioned in the vendor profile.
                // These presets are considered not installed.
                auto printer_model   = config.opt_string("printer_model");
                if (printer_model.empty()) {
                    BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                        section.first << "\" defines no printer model, it will be ignored.";
                    continue;
                }
                auto printer_variant = config.opt_string("printer_variant");
                if (printer_variant.empty()) {
                    BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                        section.first << "\" defines no printer variant, it will be ignored.";
                    continue;
                }
                auto it_model = std::find_if(vendor_profile->models.cbegin(), vendor_profile->models.cend(),
                    [&](const VendorProfile::PrinterModel &m) { return m.id == printer_model; }
                );
                if (it_model == vendor_profile->models.end()) {
                    BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                        section.first << "\" defines invalid printer model \"" << printer_model << "\", it will be ignored.";
                    continue;
                }
                auto it_variant = it_model->variant(printer_variant);
                if (it_variant == nullptr) {
                    BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                        section.first << "\" defines invalid printer variant \"" << printer_variant << "\", it will be ignored.";
                    continue;
                }
                const Preset *preset_existing = presets->find_preset(section.first, false);
                if (preset_existing != nullptr) {
                    BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                        section.first << "\" has already been loaded from another Config Bundle.";
                    continue;
                }
            } else if (! flags.has(LoadConfigBundleAttribute::LoadSystem)) {
                // This is a user config bundle.
                const Preset *existing = presets->find_preset(preset_name, false);
                if (existing != nullptr) {
                    if (existing->is_system) {
    					assert(existing->vendor != nullptr);
                        BOOST_LOG_TRIVIAL(error) << "Error in a user provided Config Bundle \"" << path << "\": The " << presets->name() << " preset \"" <<
    						existing->name << "\" is a system preset of vendor " << existing->vendor->name << " and it will be ignored.";
                        continue;
                    } else {
                        assert(existing->vendor == nullptr);
                        BOOST_LOG_TRIVIAL(trace) << "A " << presets->name() << " preset \"" << existing->name << "\" was overwritten with a preset from user Config Bundle \"" << path << "\"";
                    }
                } else {
					BOOST_LOG_TRIVIAL(trace) << "A new " << presets->name() << " preset \"" << preset_name << "\" was imported from user Config Bundle \"" << path << "\"";
                }
            }
            // Decide a full path to this .ini file.
            auto file_name = boost::algorithm::iends_with(preset_name, ".json") ? preset_name : preset_name + ".json";
            //BBS: change directoties by design
            auto file_path = (boost::filesystem::path(data_dir())  /PRESET_SYSTEM_DIR/ presets->section_name() / file_name).make_preferred();
            // Load the preset into the list of presets, save it to disk.
            Preset &loaded = presets->load_preset(file_path.string(), preset_name, std::move(config), false);
            if (flags.has(LoadConfigBundleAttribute::SaveImported))
                loaded.save(nullptr);
            if (flags.has(LoadConfigBundleAttribute::LoadSystem)) {
                loaded.is_system = true;
                loaded.vendor = vendor_profile;
            }

            // Derive the profile logical name aka alias from the preset name if the alias was not stated explicitely.
            if (alias_name.empty()) {
                size_t end_pos = preset_name.find_first_of("@");
	            if (end_pos != std::string::npos) {
	                alias_name = preset_name.substr(0, end_pos);
	                if (renamed_from.empty())
	                	// Add the preset name with the '@' character removed into the "renamed_from" list.
	                	renamed_from.emplace_back(alias_name + preset_name.substr(end_pos + 1));
                    boost::trim_right(alias_name);
	            }
	        }
	        if (alias_name.empty())
	        	loaded.alias = preset_name;
	        else
	         	loaded.alias = std::move(alias_name);
	        loaded.renamed_from = std::move(renamed_from);
            if (! substitution_context.empty())
                substitutions.push_back({
                    preset_name, presets->type(), PresetConfigSubstitutions::Source::ConfigBundle,
                    std::string(), std::move(substitution_context.substitutions) });
            ++ presets_loaded;
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", got preset %1%, from %2%")%loaded.name %path;
        }

        if (ph_printers != nullptr) {
            // Load the physical printer
            const DynamicPrintConfig& default_config = ph_printers->default_config();
            DynamicPrintConfig        config = default_config;

            substitution_context.substitutions.clear();
            try {
                for (auto& kvp : section.second)
                    config.set_deserialize(kvp.first, kvp.second.data(), substitution_context);
            } catch (const ConfigurationError &e) {
                throw ConfigurationError(format("Invalid configuration bundle \"%1%\", section [%2%]: ", path, section.first) + e.what());
            }

            // Report configuration fields, which are misplaced into a wrong group.
            std::string incorrect_keys = Preset::remove_invalid_keys(config, default_config);
            if (!incorrect_keys.empty())
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The physical printer \"" <<
                section.first << "\" contains the following incorrect keys: " << incorrect_keys << ", which were removed";

            const PhysicalPrinter* ph_printer_existing = ph_printers->find_printer(ph_printer_name, false);
            if (ph_printer_existing != nullptr) {
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The physical printer \"" <<
                    section.first << "\" has already been loaded from another Config Bundle.";
                continue;
            }

            // Decide a full path to this .ini file.
            //BBS: change directoties by design
            auto file_name = boost::algorithm::iends_with(ph_printer_name, ".json") ? ph_printer_name : ph_printer_name + ".json";
            auto file_path = (boost::filesystem::path(data_dir())/PRESET_SYSTEM_DIR/"physical_printer" / file_name).make_preferred();
            // Load the preset into the list of presets, save it to disk.
            ph_printers->load_printer(file_path.string(), ph_printer_name, std::move(config), false, flags.has(LoadConfigBundleAttribute::SaveImported));
            if (! substitution_context.empty())
                substitutions.push_back({
                    ph_printer_name, Preset::TYPE_PHYSICAL_PRINTER, PresetConfigSubstitutions::Source::ConfigBundle,
                    std::string(), std::move(substitution_context.substitutions) });
            ++ ph_printers_loaded;
        }
    }

    // 3) Activate the presets and physical printer if any exists.
    if (! flags.has(LoadConfigBundleAttribute::LoadSystem)) {
        if (! active_print.empty())
            prints.select_preset_by_name(active_print, true);
        if (! active_sla_print.empty())
            sla_prints.select_preset_by_name(active_sla_print, true);
        if (! active_sla_material.empty())
            sla_materials.select_preset_by_name(active_sla_material, true);
        if (! active_printer.empty())
            printers.select_preset_by_name(active_printer, true);
        if (! active_physical_printer.empty())
            physical_printers.select_printer(active_physical_printer, active_printer);
        // Activate the first filament preset.
        if (! active_filaments.empty() && ! active_filaments.front().empty())
            filaments.select_preset_by_name(active_filaments.front(), true);
        this->update_multi_material_filament_presets();
        for (size_t i = 0; i < std::min(this->filament_presets.size(), active_filaments.size()); ++ i)
            this->filament_presets[i] = filaments.find_preset(active_filaments[i], true)->name;
        this->update_compatible(PresetSelectCompatibleType::Never);
    }

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", finished, presets_loaded %1%, ph_printers_loaded %2%")%presets_loaded %ph_printers_loaded;
    return std::make_pair(std::move(substitutions), presets_loaded + ph_printers_loaded);
}*/

//BBS: Load a config bundle file from json
std::pair<PresetsConfigSubstitutions, size_t> PresetBundle::load_vendor_configs_from_json(
    const std::string &path, const std::string &vendor_name, LoadConfigBundleAttributes flags, ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    // Enable substitutions for user config bundle, throw an exception when loading a system profile.
    ConfigSubstitutionContext  substitution_context { compatibility_rule };
    PresetsConfigSubstitutions substitutions;

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, path %1%, compatibility_rule %2%")%path.c_str()%compatibility_rule;
    if (flags.has(LoadConfigBundleAttribute::ResetUserProfile) || flags.has(LoadConfigBundleAttribute::LoadSystem))
        // Reset this bundle, delete user profile files if SaveImported.
        this->reset(flags.has(LoadConfigBundleAttribute::SaveImported));

    // 1) load the vroot json and construct the vendor profile
    VendorProfile vendor_profile(vendor_name);
    std::string root_file = path + "/" + vendor_name + ".json";
    std::vector<std::pair<std::string, std::string>> machine_model_subfiles;
    std::vector<std::pair<std::string, std::string>> process_subfiles;
    std::vector<std::pair<std::string, std::string>> filament_subfiles;
    std::vector<std::pair<std::string, std::string>> machine_subfiles;
    auto get_name_and_subpath = [this](json::iterator& it, std::vector<std::pair<std::string, std::string>>& subfile_map) {
        if (it.value().is_array()) {
            for (auto iter1 = it.value().begin(); iter1 != it.value().end(); iter1++) {
                if (iter1.value().is_object()) {
                    std::string name, subpath;
                    for (auto iter2 = iter1.value().begin(); iter2 != iter1.value().end(); iter2++) {
                        if (iter2.value().is_string()) {
                            if (boost::iequals(iter2.key(), BBL_JSON_KEY_NAME)) {
                                name = iter2.value();
                            } else if (boost::iequals(iter2.key(), BBL_JSON_KEY_SUB_PATH)) {
                                subpath = iter2.value();
                            }
                        }
                        else {
                            ++m_errors;
                            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": invalid value type for " << iter2.key();
                        }
                    }
                    if (!name.empty() && !subpath.empty())
                        subfile_map.push_back(std::make_pair(name, subpath));
                } else {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": invalid type for " << iter1.key();
                }
            }
        } else {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": invalid type for " << it.key();
        }
    };
    try {
        boost::nowide::ifstream ifs(root_file);
        json j;
        ifs >> j;
        //parse the json elements
        for (auto it = j.begin(); it != j.end(); it++) {
            if (boost::iequals(it.key(), BBL_JSON_KEY_VERSION)) {
                //get version
                std::string version_str = it.value();
                auto config_version = Semver::parse(version_str);
                if (! config_version) {
                    throw ConfigurationError((boost::format("vendor %1%'s config version: %2% invalid\nSuggest cleaning the directory %3% firstly")
                        % vendor_name % version_str % path).str());
                } else {
                    vendor_profile.config_version = std::move(*config_version);
                }
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_URL)) {
                //get url
                vendor_profile.config_update_url = it.value();
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_DESCRIPTION)) {
                //get description
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< ": parse "<<root_file<<", got description:  " << it.value();
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_NAME)) {
                //get name
                vendor_profile.name = it.value();
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_MACHINE_MODEL_LIST)) {
                //get machine model list
                get_name_and_subpath(it, machine_model_subfiles);
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_PROCESS_LIST)) {
                //get process list
                get_name_and_subpath(it, process_subfiles);
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_FILAMENT_LIST)) {
                //get filament list
                get_name_and_subpath(it, filament_subfiles);
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_MACHINE_LIST)) {
                //get machine list
                get_name_and_subpath(it, machine_subfiles);
            }
        }
    }
    catch(nlohmann::detail::parse_error &err) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<<root_file<<" got a nlohmann::detail::parse_error, reason = " << err.what();
        throw ConfigurationError((boost::format("Failed loading configuration file %1%: %2%\nSuggest cleaning the directory %3% firstly")
                %root_file %err.what() % path).str());
        //goto __error_process;
    }

    if (flags.has(LoadConfigBundleAttribute::LoadFilamentOnly)) {
        machine_model_subfiles.clear();
        machine_subfiles.clear();
        process_subfiles.clear();
    }

    //2) paste the machine model
    for (auto& machine_model : machine_model_subfiles)
    {
        std::string subfile = path + "/" + vendor_name + "/" + machine_model.second;
        VendorProfile::PrinterModel model;
        model.id = machine_model.first;
        try {
            boost::nowide::ifstream ifs(subfile);
            json j;
            ifs >> j;
            //parse the json elements
            for (auto it = j.begin(); it != j.end(); it++) {
                if (boost::iequals(it.key(), BBL_JSON_KEY_VERSION)) {
                    //get version
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_URL)) {
                    //get url
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_NAME)) {
                    //get name
                    model.name = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_MODEL_ID)) {
                    //get model_id
                    model.model_id = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_NOZZLE_DIAMETER)) {
                    //get nozzle diameter
                    std::string nozzle_diameters = it.value();
                    std::vector<std::string> variants;
                    if (Slic3r::unescape_strings_cstyle(nozzle_diameters, variants)) {
                        for (const std::string &variant_name : variants) {
                            if (model.variant(variant_name) == nullptr)
                                model.variants.emplace_back(VendorProfile::PrinterVariant(variant_name));
                        }
                    } else {
                        ++m_errors;
                        BOOST_LOG_TRIVIAL(error)<< __FUNCTION__ << boost::format(": invalid nozzle_diameters %1% for Vendor %1%") % nozzle_diameters % vendor_name;
                    }
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_PRINTER_TECH)) {
                    //get printer tech
                    if (boost::algorithm::starts_with(it.value(), "SL"))
                        model.technology = ptSLA;
                    else
                        model.technology = ptFFF;
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_FAMILY)) {
                    //get family
                    model.family = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_BED_MODEL)) {
                    //get bed model
                    model.bed_model = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_BED_TEXTURE)) {
                    //get bed texture
                    model.bed_texture = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_HOTEND_MODEL)) {
                    model.hotend_model = it.value();
                }else if(boost::iequals(it.key(), BBL_JSON_KEY_DEFAULT_BED_TYPE)){
                    model.default_bed_type = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_DEFAULT_MATERIALS)) {
                    //get machine list
                    std::string default_materials_field = it.value();
                   if (Slic3r::unescape_strings_cstyle(default_materials_field, model.default_materials)) {
                    	Slic3r::sort_remove_duplicates(model.default_materials);
                        if (! model.default_materials.empty() && model.default_materials.front().empty())
                            // An empty material was inserted into the list of default materials. Remove it.
                            model.default_materials.erase(model.default_materials.begin());
                    } else {
                        ++m_errors;
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": invalid default_materials %1% for Vendor %1%") % default_materials_field % vendor_name;
                    }
                }
            }
        }
        catch(nlohmann::detail::parse_error &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<< subfile <<" got a nlohmann::detail::parse_error, reason = " << err.what();
            throw ConfigurationError((boost::format("Failed loading configuration file %1%: %2%\nSuggest cleaning the directory %3% firstly")
                %subfile %err.what() % path).str());
        }

        if (! model.id.empty() && ! model.variants.empty())
            vendor_profile.models.push_back(std::move(model));
    }

    //insert the vendor profile
    this->vendors.emplace(vendor_name, vendor_profile);
    const VendorProfile* current_vendor_profile = &this->vendors[vendor_name];

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", loaded vendor profile, name %1%, id %2%, version %3%")%vendor_profile.name%vendor_profile.id%vendor_profile.config_version.to_string();

    if (flags.has(LoadConfigBundleAttribute::LoadVendorOnly))
        return std::make_pair(PresetsConfigSubstitutions{}, 0);

    // 3) paste the process/filament/print configs
    size_t                   presets_loaded = 0;
    const bool cache_enabled = flags.has(LoadConfigBundleAttribute::LoadSystem) && !validation_mode;
    PresetConfigCache parsed_config_cache(boost::filesystem::path(path) / vendor_name,
                                          vendor_name, compatibility_rule, cache_enabled);

    auto parse_subfile = [this, path, vendor_name, current_vendor_profile, &parsed_config_cache](
        ConfigSubstitutionContext& substitution_context,
        PresetsConfigSubstitutions& substitutions,
        LoadConfigBundleAttributes& flags,
        const std::pair<std::string, std::string>& subfile_iter,
        std::string& missing_parent,
        std::map<std::string, DynamicPrintConfig>& config_maps,
        std::map<std::string, DynamicPrintConfig>& template_sources,
        std::map<std::string, std::string>& filament_id_maps,
        PresetCollection* presets_collection,
        size_t& count) -> std::string {

        std::string subfile = path + "/" + vendor_name + "/" + subfile_iter.second;
        // Load the print, filament or printer preset.
        std::string               preset_name;
        DynamicPrintConfig        config;
        DynamicPrintConfig        typed_defaults;
        std::string 			  alias_name, inherits, description, instantiation, setting_id, filament_id;
        std::vector<std::string>  renamed_from;
        const DynamicPrintConfig* default_config = nullptr;
        std::string               reason;
        try {
            std::map<std::string, std::string> key_values;
            substitution_context.substitutions.clear();
            substitution_context.unrecogized_keys.clear();

            DynamicPrintConfig config_src;
            const bool cache_hit = parsed_config_cache.load(subfile_iter.second, config_src, key_values,
                                                            substitution_context.unrecogized_keys);
            if (!cache_hit) {
                config_src.load_from_json(subfile, substitution_context, false, key_values, reason);
                if (reason.empty() && substitution_context.empty())
                    parsed_config_cache.store(subfile_iter.second, config_src, key_values,
                                              substitution_context.unrecogized_keys);
                else
                    parsed_config_cache.erase(subfile_iter.second);
            }
            if (!reason.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": load config file "<<subfile<<" Failed!";
                return reason;
            }
            // Drop the legacy machine value before even a cached parent template can pass it on.
            if (presets_collection->type() == Preset::TYPE_PRINTER)
                config_src.erase("wait_for_temperature_after_toolchange");
            if (presets_collection->type() == Preset::TYPE_FILAMENT) {
                // As in legacy imports, Creality system filaments leave colour selection to the slot.
                // Filter native files and cache hits before templates pass the colour to their children.
                if (flags.has(LoadConfigBundleAttribute::LoadSystem) && vendor_name == "Creality")
                    config_src.erase("default_filament_colour");
                try {
                    validate_filament_constraint_cardinality(config_src, 1);
                } catch (const ConfigurationError &error) {
                    ++m_errors;
                    return error.what();
                }
            }
            preset_name = key_values[BBL_JSON_KEY_NAME];
            description     = key_values[BBL_JSON_KEY_DESCRIPTION];
            instantiation   = key_values[BBL_JSON_KEY_INSTANTIATION];
            auto setting_it = key_values.find(BBL_JSON_KEY_SETTING_ID);
            if (setting_it != key_values.end())
                setting_id = setting_it->second;
            auto filament_it = key_values.find(BBL_JSON_KEY_FILAMENT_ID);
            if (filament_it != key_values.end())
                filament_id = filament_it->second;
            //check whether it inherits other preset or not
            auto it1 = key_values.find(BBL_JSON_KEY_INHERITS);
            if (it1 != key_values.end()) {
                inherits = it1->second;
                auto it2 = config_maps.find(inherits);
                if (it2 != config_maps.end()) {
                    // An untyped shared template acquires legacy selectors from the
                    // default preset. Only explicitly supplied fields are inherited
                    // when the child declares a type table for the first time.
                    const auto source = template_sources.find(inherits);
                    if (has_nozzle_type_parameters(config_src) && !has_nozzle_type_parameters(it2->second) &&
                        source != template_sources.end()) {
                        validate_nozzle_parameter_inheritance(source->second, config_src);
                        // Start with clean defaults. Never strip or resize explicit inherited fields.
                        typed_defaults = presets_collection->type() == Preset::TYPE_PRINTER ?
                            presets_collection->default_preset_for(config_src).config : presets_collection->default_preset().config;
                        const auto table = presets_collection->type() == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                            presets_collection->type() == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
                        prepare_nozzle_type_parameter_defaults(typed_defaults, table, &config_src);
                        typed_defaults.apply(source->second);
                        default_config = &typed_defaults;
                    } else {
                        validate_nozzle_parameter_inheritance(it2->second, config_src);
                        default_config = &it2->second;
                    }
                    if (filament_id.empty() && (presets_collection->type() == Preset::TYPE_FILAMENT)) {
                        auto filament_id_map_iter = filament_id_maps.find(inherits);
                        if (filament_id_map_iter != filament_id_maps.end()) {
                            filament_id = filament_id_map_iter->second;
                        }
                    }
                }
                else {
                    missing_parent = inherits;
                    reason = "Can not find inherits: " + inherits;
                    return reason;
                }
            }
            else {
                if (presets_collection->type() == Preset::TYPE_PRINTER)
                    default_config = &presets_collection->default_preset_for(config_src).config;
                else
                    default_config = &presets_collection->default_preset().config;
            }
            config = *default_config;
            if (inherits.empty() && has_nozzle_type_parameters(config_src)) {
                const NozzleParameterTable table = presets_collection->type() == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                    presets_collection->type() == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
                prepare_nozzle_type_parameter_defaults(config, table, &config_src);
            }
            config.apply(config_src);
            if (has_nozzle_type_parameters(config)) {
                const NozzleParameterTable table = presets_collection->type() == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
                    presets_collection->type() == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
                validate_nozzle_parameter_table(config, table);
            }
            if (instantiation == "false" && "Template" != vendor_name) {
                if (!has_nozzle_type_parameters(config)) {
                    auto &source = template_sources[preset_name];
                    if (auto parent = template_sources.find(inherits); parent != template_sources.end())
                        source = parent->second;
                    source.apply(config_src);
                }
                config_maps.emplace(preset_name, std::move(config));
                if ((presets_collection->type() == Preset::TYPE_FILAMENT) && (!filament_id.empty()))
                    filament_id_maps.emplace(preset_name, filament_id);
                return reason;
            }
            if (config.has("alias"))
                alias_name = (dynamic_cast<const ConfigOptionString *>(config.option("alias")))->value;
            if (config.has("renamed_from")) {
                const ConfigOptionVectorBase *vec = static_cast<const ConfigOptionVectorBase*>(config.option("renamed_from"));
                renamed_from = vec->vserialize();
            }
            Preset::normalize(config);
        }
        catch (const ConfigurationError &err) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": invalid config " << subfile << ": " << err.what();
            return err.what();
        }
        catch(nlohmann::detail::parse_error &err) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<< subfile <<" got a nlohmann::detail::parse_error, reason = " << err.what();
            reason = std::string("json parse error") + err.what();
            return reason;
        }

        // Report configuration fields, which are misplaced into a wrong group.
        std::string incorrect_keys = Preset::remove_invalid_keys(config, *default_config);
        if (!incorrect_keys.empty()) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": The config " << subfile << " contains incorrect keys: " << incorrect_keys
                                     << ", which were removed";
        }

        if (presets_collection->type() == Preset::TYPE_PRINTER) {
            // Filter out printer presets, which are not mentioned in the vendor profile.
            // These presets are considered not installed.
            auto printer_model   = config.opt_string("printer_model");
            if (printer_model.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines no printer model, it will be ignored.";
                reason = std::string("can not find printer_model");
                return reason;
            }
            auto printer_variant = config.opt_string("printer_variant");
            if (printer_variant.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines no printer variant, it will be ignored.";
                reason = std::string("can not find printer_variant");
                return reason;
            }
            auto it_model = std::find_if(current_vendor_profile->models.cbegin(), current_vendor_profile->models.cend(),
                [&](const VendorProfile::PrinterModel &m) { return m.id == printer_model; }
            );
            if (it_model == current_vendor_profile->models.end()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines invalid printer model \"" << printer_model << "\", it will be ignored.";
                reason = std::string("can not find printer model in vendor profile");
                return reason;
            }
            auto it_variant = it_model->variant(printer_variant);
            if (it_variant == nullptr) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines invalid printer variant \"" << printer_variant << "\", it will be ignored.";
                reason = std::string("can not find printer_variant in vendor profile");
                return reason;
            }
        }
        const Preset *preset_existing = presets_collection->find_preset(preset_name, false);
        if (preset_existing != nullptr) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                preset_name << "\" has already been loaded from another Config Bundle.";
            reason = std::string("duplicated defines");
            return reason;
        }

        auto file_path = (boost::filesystem::path(data_dir())  /PRESET_SYSTEM_DIR/ vendor_name / subfile_iter.second).make_preferred();
        if(validation_mode)
            file_path = (boost::filesystem::path(data_dir()) / vendor_name / subfile_iter.second).make_preferred();

        // Load the preset into the list of presets, save it to disk.
        Preset &loaded = presets_collection->load_preset(file_path.string(), preset_name, std::move(config), false);
        if (flags.has(LoadConfigBundleAttribute::LoadSystem)) {
            loaded.is_system = true;
            loaded.vendor = current_vendor_profile;
            loaded.version = current_vendor_profile->config_version;
            loaded.description = description;
            loaded.setting_id = setting_id;
            loaded.filament_id = filament_id;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << loaded.name << " load filament_id: " << filament_id;
            if (presets_collection->type() == Preset::TYPE_FILAMENT) {
                if (filament_id.empty() && "Template" != vendor_name) {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": can not find filament_id for " << preset_name;
                    //throw ConfigurationError(format("can not find inherits %1% for %2%", inherits, preset_name));
                    reason = "Can not find filament_id for " + preset_name;
                    return reason;
                }
                else {
                    filament_id_maps.emplace(preset_name, filament_id);
                }
            }
        }

        // Derive the profile logical name aka alias from the preset name if the alias was not stated explicitely.
        if (alias_name.empty()) {
            size_t end_pos = preset_name.find_first_of("@");
            if (end_pos != std::string::npos) {
                alias_name = preset_name.substr(0, end_pos);
                if (renamed_from.empty())
                    // Add the preset name with the '@' character removed into the "renamed_from" list.
                    renamed_from.emplace_back(alias_name + preset_name.substr(end_pos + 1));
                boost::trim_right(alias_name);
            }
        }
        if (alias_name.empty())
            loaded.alias = preset_name;
        else {
            loaded.alias = std::move(alias_name);
            filaments.set_printer_hold_alias(loaded.alias, loaded);
        }
        loaded.renamed_from = std::move(renamed_from);
        if (! substitution_context.empty())
            substitutions.push_back({
                preset_name, presets_collection->type(), PresetConfigSubstitutions::Source::ConfigBundle,
                std::string(), std::move(substitution_context.substitutions) });
        config_maps.emplace(preset_name, loaded.config);
        ++count;
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", got preset %1%, from %2%")%loaded.name %subfile;
        return reason;
    };

    // Older vendor indexes can list an instance before its template. Resolve that
    // template on demand, keeping the index order for unrelated presets.
    auto load_group = [&](const std::vector<std::pair<std::string, std::string>>& files, PresetCollection& collection) {
        std::map<std::string, DynamicPrintConfig> configs, template_sources;
        std::map<std::string, std::string> filament_ids;
        std::map<std::string, size_t> by_name;
        for (size_t i = 0; i < files.size(); ++i)
            by_name.emplace(files[i].first, i);

        enum class State { Unseen, Loading, Loaded };
        std::vector<State> state(files.size(), State::Unseen);
        std::vector<size_t> pending;
        for (size_t i = 0; i < files.size(); ++i) {
            if (state[i] == State::Loaded) continue;
            pending.push_back(i);
            while (!pending.empty()) {
                const size_t current = pending.back();
                state[current] = State::Loading;
                std::string missing_parent;
                const auto& file = files[current];
                std::string reason = parse_subfile(substitution_context, substitutions, flags, file, missing_parent,
                                                   configs, template_sources, filament_ids, &collection, presets_loaded);
                if (reason.empty()) {
                    state[current] = State::Loaded;
                    pending.pop_back();
                    continue;
                }
                if (!missing_parent.empty()) {
                    const auto parent = by_name.find(missing_parent);
                    if (parent != by_name.end()) {
                        if (state[parent->second] == State::Unseen) {
                            pending.push_back(parent->second);
                            continue;
                        }
                        if (state[parent->second] == State::Loading)
                            reason = "Inheritance cycle involving " + missing_parent;
                    }
                }
                ++m_errors;
                const std::string full_path = path + "/" + vendor_name + "/" + file.second;
                BOOST_LOG_TRIVIAL(error) << "Failed loading " << full_path << ": " << reason;
                throw ConfigurationError((boost::format("Failed loading configuration file %1%: %2%") % full_path % reason).str());
            }
        }
    };
    load_group(process_subfiles, prints);
    load_group(filament_subfiles, filaments);
    load_group(machine_subfiles, printers);

    parsed_config_cache.save_async();
    BOOST_LOG_TRIVIAL(warning) << "PresetConfigCache: vendor=" << vendor_name
                            << ", hits=" << parsed_config_cache.hits()
                            << ", misses=" << parsed_config_cache.misses();

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", finished, presets_loaded %1%")%presets_loaded;
    return std::make_pair(std::move(substitutions), presets_loaded);
}

void PresetBundle::migrate_flush_volume_matrix_for_nozzle_count_change(size_t old_nozzle_count, size_t new_nozzle_count)
{
    if (printers.get_edited_preset().printer_technology() != ptFFF)
        return;

    old_nozzle_count = std::max<size_t>(1, old_nozzle_count);
    new_nozzle_count = std::max<size_t>(1, new_nozzle_count);
    if (old_nozzle_count == new_nozzle_count)
        return;

    const size_t filament_count = filament_presets.size();
    const size_t block_size = filament_count * filament_count;
    ConfigOptionFloats *matrix_opt = project_config.option<ConfigOptionFloats>("flush_volumes_matrix");
    std::vector<double> &matrix = matrix_opt->values;

    if (block_size == 0) {
        matrix.clear();
        return;
    }

    if (uses_shared_flush_matrix(*this) &&
        (collapse_flush_matrix(matrix, filament_count, new_nozzle_count) ||
         collapse_flush_matrix(matrix, filament_count, old_nozzle_count)))
        return;

    const size_t expected_new_size = block_size * new_nozzle_count;
    if (matrix.size() == expected_new_size)
        return;

    size_t source_nozzle_count = 0;
    if (matrix.size() == block_size * old_nozzle_count)
        source_nozzle_count = old_nozzle_count;
    else if (matrix.size() == block_size)
        source_nozzle_count = 1;

    std::vector<double> new_matrix(expected_new_size, 0.0);
    if (source_nozzle_count > 0) {
        for (size_t nozzle_idx = 0; nozzle_idx < new_nozzle_count; ++nozzle_idx) {
            const size_t source_nozzle_idx = nozzle_idx < source_nozzle_count ? nozzle_idx : 0;
            const auto source_begin = matrix.begin() + source_nozzle_idx * block_size;
            std::copy(source_begin, source_begin + block_size, new_matrix.begin() + nozzle_idx * block_size);
        }
    } else {
        const std::vector<double> &filaments = project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values;
        auto filament_value = [&filaments](size_t index) {
            return index < filaments.size() ? filaments[index] : 140.0;
        };
        for (size_t nozzle_idx = 0; nozzle_idx < new_nozzle_count; ++nozzle_idx)
            for (size_t from = 0; from < filament_count; ++from)
                for (size_t to = 0; to < filament_count; ++to)
                    new_matrix[nozzle_idx * block_size + from * filament_count + to] =
                        from == to ? 0.0 : filament_value(2 * from) + filament_value(2 * to + 1);

        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": invalid flush matrix size " << matrix.size()
                                   << ", expected " << block_size * old_nozzle_count
                                   << " for " << old_nozzle_count << " nozzles; rebuilt for "
                                   << new_nozzle_count << " nozzles";
    }

    for (size_t nozzle_idx = 0; nozzle_idx < new_nozzle_count; ++nozzle_idx)
        for (size_t filament_idx = 0; filament_idx < filament_count; ++filament_idx)
            new_matrix[nozzle_idx * block_size + filament_idx * filament_count + filament_idx] = 0.0;

    matrix = std::move(new_matrix);
}

// The generic polymer field (PLA) is insufficient for display-to-spectrum
// lookup: distinct product families can share the same official RGB color.
static std::vector<std::string> mixed_filament_materials(PresetBundle &bundle)
{
    std::vector<std::string> materials;
    materials.reserve(bundle.filament_presets.size());
    for (const std::string &name : bundle.filament_presets) {
        Preset *preset = bundle.filaments.find_preset(name, false);
        std::string display_type;
        // Count transactions carry resolved slot names without copying the
        // preset catalogue. Keep their product identity instead of using Default.
        std::string material = preset ? preset->config.get_filament_type(display_type) : name;
        if (preset && !material.empty() && !preset->name.empty())
            material = preset->name;
        material = material.substr(0, material.find('@'));
        while (!material.empty() && std::isspace(static_cast<unsigned char>(material.back())))
            material.pop_back();
        materials.push_back(std::move(material));
    }
    return materials;
}

void PresetBundle::update_multi_material_filament_presets(size_t to_delete_filament_id, size_t old_num_filaments_override, int replace_filament_id)
{
    m_last_filament_id_remap.clear();
    m_last_filament_palette_append = {};
    if (printers.get_edited_preset().printer_technology() != ptFFF)
        return;

    size_t num_filaments = this->filament_presets.size();
    
    if (to_delete_filament_id == -1)
        to_delete_filament_id = num_filaments;
    
    // Filament-count changes only resize each nozzle's F x F block. Nozzle-count
    // changes are handled explicitly by migrate_flush_volume_matrix_for_nozzle_count_change().
    auto& stored_matrix = project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values;
    const size_t old_number_of_filaments = old_num_filaments_override > 0 ? old_num_filaments_override : num_filaments;
    const size_t old_block_size = old_number_of_filaments * old_number_of_filaments;
    size_t nozzle_nums = size_t(std::max(1, get_printer_extruder_count()));
    // The initial 4x4 default also has the length of four 2x2 blocks.
    // Only retain genuinely different legacy tables until an explicit edit.
    if (uses_shared_flush_matrix(*this) &&
        (stored_matrix.size() != old_block_size * nozzle_nums ||
         stored_matrix == FullPrintConfig::defaults().flush_volumes_matrix.values ||
         collapse_flush_matrix(stored_matrix, old_number_of_filaments, nozzle_nums)))
        nozzle_nums = 1;
    const auto& old_matrix = stored_matrix;
    const bool old_has_per_nozzle_matrices = old_number_of_filaments > 0 &&
                                              old_matrix.size() == old_block_size * nozzle_nums;
    const bool old_has_legacy_matrix = nozzle_nums > 1 && old_number_of_filaments > 0 &&
                                       old_matrix.size() == old_block_size;
    const bool old_matrix_valid = old_has_per_nozzle_matrices || old_has_legacy_matrix;

    // First verify if purging volumes presets match the number of filaments.
    std::vector<double>& filaments = this->project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values;
    const size_t flush_vector_size = 2 * num_filaments;
    const double default_from = filaments.empty() ? 140.0 : filaments[0];
    const double default_to = filaments.size() < 2 ? 140.0 : filaments[1];
    while (filaments.size() < flush_vector_size)
        filaments.push_back(filaments.size() % 2 == 0 ? default_from : default_to);
    filaments.resize(flush_vector_size);

    if (num_filaments != old_number_of_filaments || !old_has_per_nozzle_matrices) {
        size_t new_matrix_size = num_filaments * num_filaments;
        std::vector<double> new_matrix(new_matrix_size * nozzle_nums, 0);
        for (unsigned int i=0;i< num_filaments;++i)
            for (unsigned int j=0;j< num_filaments;++j) {
                if (old_matrix_valid && i < old_number_of_filaments && j < old_number_of_filaments) {
                    unsigned int old_i = i >= to_delete_filament_id ? i + 1 : i;
                    unsigned int old_j = j >= to_delete_filament_id ? j + 1 : j;
                    if (old_i < old_number_of_filaments && old_j < old_number_of_filaments) {
                        for (size_t nozzle_id = 0; nozzle_id < nozzle_nums; ++nozzle_id) {
                            const size_t old_offset = old_has_per_nozzle_matrices ? nozzle_id * old_block_size : 0;
                            new_matrix[i * num_filaments + j + new_matrix_size * nozzle_id] =
                                i == j ? 0.0 : old_matrix[old_offset + old_i * old_number_of_filaments + old_j];
                        }
                        continue;
                    }
                }
                for (size_t nozzle_id = 0; nozzle_id < nozzle_nums; ++nozzle_id)
                    new_matrix[i * num_filaments + j + new_matrix_size * nozzle_id] =
                        (i == j ? 0. : filaments[2 * i] + filaments[2 * j + 1]);
            }
        stored_matrix = std::move(new_matrix);
    }

    // === 新增：混色耗材更新逻辑 ===
    // Determine if we are deleting a physical filament.
    // to_delete_filament_id == num_filaments means "adding filaments" or "initialization" (no deletion).
    // to_delete_filament_id < old_num_filaments_override means "deleting filament at this index".
    // CRITICAL: When old_num_filaments_override == 0 and to_delete_filament_id == num_filaments,
    // it's initialization or adding filaments, NOT deletion.
    // CRITICAL: Use old_num_filaments_override for comparison, not num_filaments (which is AFTER deletion).
    const bool is_deletion = (old_num_filaments_override > 0) && (to_delete_filament_id < old_num_filaments_override);
    const bool deleting_filament = is_deletion;
    
    BOOST_LOG_TRIVIAL(warning) << "[PresetBundle] Mixed filament logic: to_delete_filament_id=" << to_delete_filament_id
                               << ", num_filaments=" << num_filaments
                               << ", old_num_filaments_override=" << old_num_filaments_override
                               << ", is_deletion=" << is_deletion;
    
    // Calculate old filament count:
    // - If old_num_filaments_override > 0: use it (caller knows the old count, e.g. update_num_filaments)
    // - If deleting: old = num_filaments + 1 (filament_presets was already shrunk)
    // - If adding or initialization: old = 0 (no old filaments, generate all)
    const size_t old_num_filaments = (old_num_filaments_override > 0) ? old_num_filaments_override :
                                     (deleting_filament ? (num_filaments + 1) : 0);
    
    const std::vector<MixedFilament> old_mixed = this->mixed_filaments.mixed_filaments();
    const auto count_allocated_mixed_slots = [](const std::vector<MixedFilament> &entries) {
        return size_t(std::count_if(entries.begin(), entries.end(),
            [](const MixedFilament &entry) { return entry.occupies_virtual_slot(); }));
    };
    const size_t old_mixed_virtual_count = count_allocated_mixed_slots(old_mixed);

    // Snapshot Texture definitions in the old N+M namespace before either
    // family moves. Loading from the committed project JSON also covers preset
    // initialization, where the GUI manager has not been hydrated yet.
    TextureMappingManager old_texture_mapping;
    const ConfigOptionString *old_texture_definitions =
        this->project_config.option<ConfigOptionString>("texture_mapping_definitions");
    const size_t texture_old_physical_count =
        old_num_filaments != 0 ? old_num_filaments : num_filaments;
    old_texture_mapping.load_definitions(
        old_texture_definitions != nullptr ? old_texture_definitions->value : std::string(),
        texture_mapping_id_context(texture_old_physical_count, this->mixed_filaments));

    m_last_filament_id_remap.clear();

    // Keep mixed (virtual) combinations in sync with physical filament deletion
    if (deleting_filament)
        this->mixed_filaments.remove_physical_filament(unsigned(to_delete_filament_id + 1), unsigned(old_num_filaments));

    // Keep project colours aligned to physical filaments, then regenerate mixed entries
    {
        ConfigOptionStrings *color_opt = this->project_config.option<ConfigOptionStrings>("filament_colour");
        if (color_opt) {
            DynamicPrintConfig &print_cfg = this->prints.get_edited_preset().config;
            
            auto get_mixed_bool = [this, &print_cfg](const std::string &key, bool fallback) {
                if (const ConfigOptionBool *opt = this->project_config.option<ConfigOptionBool>(key))
                    return opt->value;
                if (const ConfigOptionBool *opt = print_cfg.option<ConfigOptionBool>(key))
                    return opt->value;
                return fallback;
            };
            
            auto get_mixed_float = [this, &print_cfg](const std::string &key, float fallback) {
                if (const ConfigOptionFloat *opt = this->project_config.option<ConfigOptionFloat>(key))
                    return float(opt->value);
                if (const ConfigOptionFloat *opt = print_cfg.option<ConfigOptionFloat>(key))
                    return float(opt->value);
                return fallback;
            };
            
            auto get_mixed_string = [this, &print_cfg](const std::string &key) {
                if (const ConfigOptionString *opt = this->project_config.option<ConfigOptionString>(key))
                    return opt->value;
                if (const ConfigOptionString *opt = print_cfg.option<ConfigOptionString>(key))
                    return opt->value;
                return std::string("");
            };
            
            auto set_mixed_string = [this, &print_cfg](const std::string &key, const std::string &value) {
                if (ConfigOptionString *opt = print_cfg.option<ConfigOptionString>(key))
                    opt->value = value;
                else
                    print_cfg.set_key_value(key, new ConfigOptionString(value));
                if (ConfigOptionString *opt = this->project_config.option<ConfigOptionString>(key))
                    opt->value = value;
                else
                    this->project_config.set_key_value(key, new ConfigOptionString(value));
            };

            color_opt->values.resize(num_filaments, "#26A69A");

            // Keep project colours aligned to physical filaments, then reload
            // the serialized rows. On deletion, incomplete rows retain a zero
            // component and remain editable while disabled.
            std::string mixed_def_str;
            if (deleting_filament) {
                // Re-serialize from the in-memory state (already adjusted by remove_physical_filament)
                // so the string uses post-deletion component IDs.
                mixed_def_str = this->mixed_filaments.serialize_custom_entries();
            } else {
                mixed_def_str = get_mixed_string("mixed_filament_definitions");
            }

            int   gradient_mode = get_mixed_bool("mixed_filament_gradient_mode", false) ? 1 : 0;
            float lower_bound = get_mixed_float("mixed_filament_height_lower_bound", 0.04f);
            float upper_bound = get_mixed_float("mixed_filament_height_upper_bound", 0.16f);
            bool advanced_dithering = get_mixed_bool("mixed_filament_advanced_dithering", false);
            gradient_mode = std::clamp(gradient_mode, 0, 1);
            lower_bound = std::max(0.01f, lower_bound);
            upper_bound = std::max(lower_bound, upper_bound);

            this->mixed_filaments.clear_custom_entries();
            this->mixed_filaments.load_custom_entries(mixed_def_str, color_opt->values);
            this->mixed_filaments.set_physical_filament_materials(mixed_filament_materials(*this));
            this->mixed_filaments.apply_gradient_settings(gradient_mode, lower_bound, upper_bound, advanced_dithering);
            this->mixed_filaments.refresh_display_colors(color_opt->values);

            const std::string serialized = this->mixed_filaments.serialize_custom_entries();
            set_mixed_string("mixed_filament_definitions", serialized);
        }
    }

    const size_t new_mixed_virtual_count = this->mixed_filaments.virtual_count();

    // A zero old count means initialization/reload, not a known previous
    // physical layout. Its serialized IDs already describe the current layout.
    if (old_num_filaments > 0 &&
        (old_num_filaments != num_filaments ||
         old_mixed_virtual_count != new_mixed_virtual_count || deleting_filament)) {
        build_filament_id_remap(old_mixed, old_num_filaments, num_filaments, deleting_filament,
                                deleting_filament ? unsigned(to_delete_filament_id + 1) : 0u, replace_filament_id);

        restore_inner_wall_filament_references(
            mixed_filaments, old_mixed, m_last_filament_id_remap,
            num_filaments, deleting_filament && replace_filament_id >= 0);
        const ConfigOptionStrings *colors = project_config.option<ConfigOptionStrings>("filament_colour");
        if (colors != nullptr)
            mixed_filaments.refresh_display_colors(colors->values);
        const std::string definitions = mixed_filaments.serialize_custom_entries();
        project_config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
        prints.get_edited_preset().config.set_key_value("mixed_filament_definitions", new ConfigOptionString(definitions));
    }

    // Move Texture definitions into the new N+M namespace without ever storing
    // their derived runtime IDs. A removed component follows a physical merge
    // target or is removed from the recipe, preserving the stable Texture slot.
    const TextureMappingIdContext new_texture_context =
        texture_mapping_id_context(num_filaments, this->mixed_filaments);
    this->texture_mapping = old_texture_mapping;
    if (deleting_filament) {
        if (!this->texture_mapping.remap_deleted_physical_filament(
                unsigned(to_delete_filament_id + 1), replace_filament_id,
                new_texture_context)) {
            // Protected documents keep their exact original bytes. Rebuild only
            // updates the diagnostic namespace and never publishes zone IDs.
            this->texture_mapping.rebuild_layout(new_texture_context);
        }
    } else {
        this->texture_mapping.load_definitions(
            old_texture_definitions != nullptr ? old_texture_definitions->value : std::string(),
            new_texture_context);
    }

    const std::string serialized_texture_definitions =
        this->texture_mapping.serialize_definitions();
    auto store_texture_definitions = [&](DynamicPrintConfig &config) {
        if (ConfigOptionString *option =
                config.option<ConfigOptionString>("texture_mapping_definitions")) {
            option->value = serialized_texture_definitions;
        } else {
            config.set_key_value("texture_mapping_definitions",
                                 new ConfigOptionString(serialized_texture_definitions));
        }
    };
    store_texture_definitions(this->project_config);
    store_texture_definitions(this->prints.get_edited_preset().config);

    // Facet/object/layer assignments use the complete old runtime namespace,
    // so extend the prefix remap with one entry per old Texture slot. Disabled
    // and broken definitions participate exactly like ready definitions.
    if (!m_last_filament_id_remap.empty()) {
        const size_t new_texture_base = num_filaments + new_mixed_virtual_count;
        const auto &new_texture_zones = this->texture_mapping.zones();
        for (const TextureMappingZone &old_zone : old_texture_mapping.zones()) {
            unsigned int mapped = 0;
            const auto found = std::find_if(
                new_texture_zones.begin(), new_texture_zones.end(),
                [&old_zone](const TextureMappingZone &zone) {
                    return zone.stable_id == old_zone.stable_id;
                });
            if (found != new_texture_zones.end()) {
                const size_t zone_offset =
                    size_t(std::distance(new_texture_zones.begin(), found)) + 1;
                if (new_texture_base <=
                    size_t(std::numeric_limits<unsigned int>::max()) - zone_offset) {
                    mapped = unsigned(new_texture_base + zone_offset);
                }
            }
            m_last_filament_id_remap.push_back(mapped);
        }
    }
}

void PresetBundle::update_compatible(PresetSelectCompatibleType select_other_print_if_incompatible, PresetSelectCompatibleType select_other_filament_if_incompatible,
                                     bool switching_fff_model)
{
    const Preset					&printer_preset					    = this->printers.get_edited_preset();
	const PresetWithVendorProfile    printer_preset_with_vendor_profile = this->printers.get_preset_with_vendor_profile(printer_preset);

    class PreferedProfileMatch
    {
    public:
        PreferedProfileMatch(const std::string &prefered_alias, const std::string &prefered_name) :
            m_prefered_alias(prefered_alias), m_prefered_name(prefered_name) {}

        int operator()(const Preset &preset) const
        {
            return
                preset.is_default || preset.is_external ?
                    // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
                    0 :
                    ! m_prefered_alias.empty() && m_prefered_alias == preset.alias ?
                        // Matching an alias, always take this preset with priority.
                        std::numeric_limits<int>::max() :
                        // Otherwise take the prefered profile, or the first compatible.
                        preset.name == m_prefered_name;
        }

    private:
        const std::string  m_prefered_alias;
        const std::string &m_prefered_name;
    };

    // Matching by the layer height in addition.
    class PreferedPrintProfileMatch : public PreferedProfileMatch
    {
    public:
        PreferedPrintProfileMatch(const Preset *preset, const std::string &prefered_name) :
            PreferedProfileMatch(preset ? preset->alias : std::string(), prefered_name), m_prefered_layer_height(preset ? preset->config.opt_float("layer_height") : 0) {}

        int operator()(const Preset &preset) const
        {
            // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
            if (preset.is_default || preset.is_external)
                return 0;
            int match_quality = PreferedProfileMatch::operator()(preset);
            if (match_quality < std::numeric_limits<int>::max()) {
                match_quality += 1;
                if (m_prefered_layer_height > 0. && std::abs(preset.config.opt_float("layer_height") - m_prefered_layer_height) < 0.0005)
                    match_quality *= 10;
            }
            return match_quality;
        }

    private:
        const double m_prefered_layer_height;
    };

    // Matching by the layer height in addition.
    class PreferedFilamentProfileMatch : public PreferedProfileMatch
    {
    public:
        PreferedFilamentProfileMatch(const Preset *preset, const std::string &prefered_name) :
            PreferedProfileMatch(preset ? preset->alias : std::string(), prefered_name),
            m_prefered_filament_type(preset ? preset->config.opt_string("filament_type", 0) : std::string()) {}

        int operator()(const Preset &preset) const
        {
            // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
            if (preset.is_default || preset.is_external)
                return 0;
            int match_quality = PreferedProfileMatch::operator()(preset);
            if (match_quality < std::numeric_limits<int>::max()) {
                match_quality += 1;
                if (! m_prefered_filament_type.empty() && m_prefered_filament_type == preset.config.opt_string("filament_type", 0))
                    match_quality *= 10;
            }
            return match_quality;
        }

    private:
        const std::string m_prefered_filament_type;
    };

    // Matching by the layer height in addition.
    class PreferedFilamentsProfileMatch
    {
    public:
        PreferedFilamentsProfileMatch(const Preset *preset, const std::vector<std::string> &prefered_names) :
            m_prefered_alias(preset ? preset->alias : std::string()),
            m_prefered_filament_type(preset ? preset->config.opt_string("filament_type", 0) : std::string("PLA")), // BBS: default choose PLA
            m_prefered_names(prefered_names)
            {}

        int operator()(const Preset &preset) const
        {
            // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
            if (preset.is_default || preset.is_external)
                return 0;
            if (! m_prefered_alias.empty() && m_prefered_alias == preset.alias)
                // Matching an alias, always take this preset with priority.
                return std::numeric_limits<int>::max();
            int match_quality = (std::find(m_prefered_names.begin(), m_prefered_names.end(), preset.name) != m_prefered_names.end()) + 1;
            if (! m_prefered_filament_type.empty() && m_prefered_filament_type == preset.config.opt_string("filament_type", 0))
                match_quality *= 10;
            return match_quality;
        }

    private:
        const std::string               m_prefered_alias;
        const std::string               m_prefered_filament_type;
        const std::vector<std::string> &m_prefered_names;
    };

    BOOST_LOG_TRIVIAL(info) << boost::format("update_compatibility for all presets enter");
	switch (printer_preset.printer_technology()) {
    case ptFFF:
    {
		assert(printer_preset.config.has("default_print_profile"));
		assert(printer_preset.config.has("default_filament_profile"));
        const std::vector<std::string> &prefered_filament_profiles = printer_preset.config.option<ConfigOptionStrings>("default_filament_profile")->values;
        this->prints.update_compatible(printer_preset_with_vendor_profile, nullptr, select_other_print_if_incompatible,
            PreferedPrintProfileMatch(this->prints.get_selected_idx() == size_t(-1) ? nullptr : &this->prints.get_edited_preset(), printer_preset.config.opt_string("default_print_profile")));
        const PresetWithVendorProfile   print_preset_with_vendor_profile = this->prints.get_edited_preset_with_vendor_profile();
        // Remember whether the filament profiles were compatible before updating the filament compatibility.
        std::vector<char> 				filament_preset_was_compatible(this->filament_presets.size(), false);
        for (size_t idx = 0; idx < this->filament_presets.size(); ++ idx) {
            Preset *preset = this->filaments.find_preset(this->filament_presets[idx], false);
            filament_preset_was_compatible[idx] = preset != nullptr && preset->is_compatible;
        }
        // Type-based materials belong to their own target diameter, not the base
        // machine's diameter. A process/UI refresh must not replace those recipes.
        const bool typed_printer = has_nozzle_type_parameters(printer_preset.config);
        const auto keep_target_recipe = [&](const Preset *preset) {
            return !switching_fff_model && typed_printer && preset != nullptr &&
                has_nozzle_type_parameters(preset->config);
        };
        const auto select_editor = keep_target_recipe(&filaments.get_edited_preset())
            ? PresetSelectCompatibleType::Never : select_other_filament_if_incompatible;
        std::vector<std::string> extra_compatible_printers;
        if (typed_printer && multi_nozzle_diameter_mode_enabled(project_config) &&
            nozzle_preset_capabilities(printer_preset.config).allows_mode(true)) {
            const std::string model = printer_model_identity(printer_preset);
            const auto *installed = printer_preset.config.option<ConfigOptionFloats>("nozzle_diameter");
            if (installed != nullptr) {
                for (const Preset &candidate : printers.get_presets()) {
                    const DynamicPrintConfig &candidate_config = nozzle_type_preset_config(candidate);
                    if (candidate.is_default || !has_nozzle_type_parameters(candidate_config) ||
                        printer_model_identity(candidate) != model)
                        continue;
                    const std::string variant = nozzle_source_string(candidate_config, "printer_variant");
                    if (variant.empty())
                        continue;
                    const double diameter = nozzle_source_diameter(variant);
                    if (std::any_of(installed->values.begin(), installed->values.end(), [diameter](double actual) {
                            return std::abs(actual - diameter) < EPSILON;
                        }))
                        extra_compatible_printers.push_back(candidate.name);
                }
            }
        }
        this->filaments.update_compatible(printer_preset_with_vendor_profile, &print_preset_with_vendor_profile, select_editor,
            PreferedFilamentsProfileMatch(this->filaments.get_selected_idx() == size_t(-1) ? nullptr : &this->filaments.get_edited_preset(), prefered_filament_profiles),
            extra_compatible_printers);
        if (select_other_filament_if_incompatible != PresetSelectCompatibleType::Never) {
            // Verify validity of the current filament presets.
            const std::string prefered_filament_profile = prefered_filament_profiles.empty() ? std::string() : prefered_filament_profiles.front();
            if (!switching_fff_model && this->filament_presets.size() == 1) {
                // The compatible profile should have been already selected for the preset editor. Just use it.
                if (!keep_target_recipe(this->filaments.find_preset(this->filament_presets.front(), false)) &&
                    (select_other_filament_if_incompatible == PresetSelectCompatibleType::Always || filament_preset_was_compatible.front()))
                    this->filament_presets.front() = this->filaments.get_edited_preset().name;
            } else {
                for (size_t idx = 0; idx < this->filament_presets.size(); ++ idx) {
                    std::string &filament_name = this->filament_presets[idx];
                    Preset      *preset = this->filaments.find_preset(filament_name, false);
                    if (!keep_target_recipe(preset) && (preset == nullptr || (switching_fff_model && !preset->is_visible) ||
                        (!preset->is_compatible &&
                        (select_other_filament_if_incompatible == PresetSelectCompatibleType::Always || filament_preset_was_compatible[idx]))))
                        // Pick a compatible profile. If there are prefered_filament_profiles, use them.
                        filament_name = this->filaments.first_compatible(
                            PreferedFilamentProfileMatch(preset,
                                (idx < prefered_filament_profiles.size()) ? prefered_filament_profiles[idx] : prefered_filament_profile)).name;
                }
                // A single project slot can differ from the source editor selection.
                if (switching_fff_model && filament_presets.size() == 1 &&
                    filaments.get_selected_preset_name() != filament_presets.front())
                    filaments.select_preset_by_name_strict(filament_presets.front());
            }
        }
		break;
    }
    case ptSLA:
    {
		assert(printer_preset.config.has("default_sla_print_profile"));
		assert(printer_preset.config.has("default_sla_material_profile"));
		this->sla_prints.update_compatible(printer_preset_with_vendor_profile, nullptr, select_other_print_if_incompatible,
            PreferedPrintProfileMatch(this->sla_prints.get_selected_idx() == size_t(-1) ? nullptr : &this->sla_prints.get_edited_preset(), printer_preset.config.opt_string("default_sla_print_profile")));
        const PresetWithVendorProfile sla_print_preset_with_vendor_profile = this->sla_prints.get_edited_preset_with_vendor_profile();
		this->sla_materials.update_compatible(printer_preset_with_vendor_profile, &sla_print_preset_with_vendor_profile, select_other_filament_if_incompatible,
            PreferedProfileMatch(this->sla_materials.get_selected_idx() == size_t(-1) ? std::string() : this->sla_materials.get_edited_preset().alias, printer_preset.config.opt_string("default_sla_material_profile")));
		break;
	}
    default: break;
    }

    BOOST_LOG_TRIVIAL(info) << boost::format("update_compatibility for all presets exit");
}

//BBS: add a API to dump current configbundle as default configbundle
/*void PresetBundle::export_current_configbundle(const std::string &path)
{
    boost::nowide::ofstream c;
    c.open(path, std::ios::out | std::ios::trunc);

    c << "# generate the configbundle for BBL" << std::endl;

    const Preset& print_selected_preset = this->prints.get_selected_preset();
    const Preset* system_print = NULL;
    const Preset& filament_selected_preset = this->filaments.get_selected_preset();
    const Preset* system_filament = NULL;
    const Preset& printer_selected_preset = this->printers.get_selected_preset();
    const Preset* system_printer = NULL;

    // Export the print
    std::string print_bbl = "@BBL-3DP";
    size_t pos = print_selected_preset.name.find(print_bbl);
    if (std::string::npos != pos)
    {
        std::string system_print_name = print_selected_preset.name.substr(0, pos + print_bbl.size());
        system_print = this->prints.find_preset(system_print_name);
        if (system_print)
        {
            c << std::endl << "[" << this->prints.section_name() << ":" << system_print->name << "]" << std::endl;
            for (const std::string &opt_key : print_selected_preset.config.keys())
            {
                if (!opt_key.compare("inherits"))
                    continue;
                const ConfigOption *option1 = system_print->config.option(opt_key);
                const ConfigOption *option2 = print_selected_preset.config.option(opt_key);
                if (option1 && option2 && (*option1 != *option2))
                    c << opt_key << " = " << print_selected_preset.config.opt_serialize(opt_key) << std::endl;
            }
            c << std::endl;
        }
    }

    // Export the filament
    std::string filament_bbl = "@BBL-3DP";
    pos = filament_selected_preset.name.find(filament_bbl);
    if (std::string::npos != pos)
    {
        std::string system_filamant_name = filament_selected_preset.name.substr(0, pos + filament_bbl.size());
        system_filament = this->filaments.find_preset(system_filamant_name);
        if (system_filament)
        {
            c << std::endl << "[" << this->filaments.section_name() << ":" << system_filament->name << "]" << std::endl;
            for (const std::string &opt_key : filament_selected_preset.config.keys())
            {
                if (!opt_key.compare("inherits"))
                    continue;
                const ConfigOption *option1 = system_filament->config.option(opt_key);
                const ConfigOption *option2 = filament_selected_preset.config.option(opt_key);
                if (option1 && option2 && (*option1 != *option2))
                    c << opt_key << " = " << filament_selected_preset.config.opt_serialize(opt_key) << std::endl;
            }
            c << std::endl;
        }
    }

	// Export the printer
    std::string printer_bbl = "BBL-3DP-001";
    pos = printer_selected_preset.name.find(printer_bbl);
    if (std::string::npos != pos)
    {
        std::string system_printer_name = printer_selected_preset.name.substr(0, pos + printer_bbl.size());
        system_printer = this->printers.find_preset(system_printer_name);
        if (system_printer)
        {
            c << std::endl << "[" << this->printers.section_name() << ":" << system_printer->name << "]" << std::endl;
            for (const std::string &opt_key : printer_selected_preset.config.keys())
            {
                c << opt_key << " = " << printer_selected_preset.config.opt_serialize(opt_key) << std::endl;
            }
            c << std::endl;
        }
    }

    c.close();
}*/


//void PresetBundle::export_configbundle(const std::string &path, bool export_system_settings, bool export_physical_printers/* = false*/)
//{
//    boost::nowide::ofstream c;
//    c.open(path, std::ios::out | std::ios::trunc);
//
//    // Put a comment at the first line including the time stamp and Slic3r version.
//    c << "# " << Slic3r::header_slic3r_generated() << std::endl;
//
//    // Export the print, filament and printer profiles.
//
//	for (const PresetCollection *presets : {
//		(const PresetCollection*)&this->prints, (const PresetCollection*)&this->filaments,
//		(const PresetCollection*)&this->sla_prints, (const PresetCollection*)&this->sla_materials,
//		(const PresetCollection*)&this->printers }) {
//        for (const Preset &preset : (*presets)()) {
//            //BBS: add project embedded preset logic and refine is_external
//            if (preset.is_default || preset.is_project_embedded || (preset.is_system && ! export_system_settings))
//            //if (preset.is_default || preset.is_external || (preset.is_system && ! export_system_settings))
//                // Only export the common presets, not external files or the default preset.
//                continue;
//            c << std::endl << "[" << presets->section_name() << ":" << preset.name << "]" << std::endl;
//            for (const std::string &opt_key : preset.config.keys())
//                c << opt_key << " = " << preset.config.opt_serialize(opt_key) << std::endl;
//        }
//    }
//
//    if (export_physical_printers) {
//        for (const PhysicalPrinter& ph_printer : this->physical_printers) {
//            c << std::endl << "[physical_printer:" << ph_printer.name << "]" << std::endl;
//            for (const std::string& opt_key : ph_printer.config.keys())
//                c << opt_key << " = " << ph_printer.config.opt_serialize(opt_key) << std::endl;
//        }
//    }
//
//    // Export the names of the active presets.
//    c << std::endl << "[presets]" << std::endl;
//    c << "print = " << this->prints.get_selected_preset_name() << std::endl;
//    c << "sla_print = " << this->sla_prints.get_selected_preset_name() << std::endl;
//    c << "sla_material = " << this->sla_materials.get_selected_preset_name() << std::endl;
//    c << "printer = " << this->printers.get_selected_preset_name() << std::endl;
//    for (size_t i = 0; i < this->filament_presets.size(); ++ i) {
//        char suffix[64];
//        if (i > 0)
//            sprintf(suffix, "_%d", (int)i);
//        else
//            suffix[0] = 0;
//        c << "filament" << suffix << " = " << this->filament_presets[i] << std::endl;
//    }
//
//    if (export_physical_printers && this->physical_printers.get_selected_idx() >= 0)
//        c << "physical_printer = " << this->physical_printers.get_selected_printer_name() << std::endl;
//#if 0
//    // Export the following setting values from the provided setting repository.
//    static const char *settings_keys[] = { "autocenter" };
//    c << "[settings]" << std::endl;
//    for (size_t i = 0; i < sizeof(settings_keys) / sizeof(settings_keys[0]); ++ i)
//        c << settings_keys[i] << " = " << settings.serialize(settings_keys[i]) << std::endl;
//#endif
//
//    c.close();
//}

//BBS: add export system preset functions
/*void PresetBundle::export_system_configs(const std::string &path)
{
    // Export the print, filament and printer profiles.
    for (const PresetCollection *presets : {
        (const PresetCollection*)&this->prints, (const PresetCollection*)&this->filaments,
        (const PresetCollection*)&this->sla_prints, (const PresetCollection*)&this->sla_materials,
        (const PresetCollection*)&this->printers }) {
        for (const Preset &preset : (*presets)()) {
            if (preset.is_system)
            {
                // Only export the system presets
                boost::nowide::ofstream c;
                std::string file_path = path + std::string("\\") + preset.name;

                c.open(file_path, std::ios::out | std::ios::trunc);

                // Put a comment at the first line including the time stamp and Slic3r version.
                c << "# " << Slic3r::header_slic3r_generated() << std::endl;
                //c << std::endl << "[" << presets->section_name() << ":" << preset.name << "]" << std::endl;
                for (const std::string &opt_key : preset.config.keys())
                    c << opt_key << " = " << preset.config.opt_serialize(opt_key) << std::endl;

                c.close();
            }
        }
    }
}*/

std::vector<std::string> PresetBundle::export_current_configs(const std::string &                     path,
                                                              std::function<int(std::string const &)> override_confirm,
                                                              bool                                    include_modify,
                                                              bool                                    export_system_settings)
{
    const Preset &print_preset    = include_modify ? prints.get_edited_preset() : prints.get_selected_preset();
    const Preset &printer_preset  = include_modify ? printers.get_edited_preset() : printers.get_selected_preset();
    std::set<Preset const *> presets { &print_preset, &printer_preset };
    for (auto &f : filament_presets) {
        auto filament_preset = filaments.find_preset(f, include_modify);
        if (filament_preset) presets.insert(filament_preset);
    }

    int overwrite = 0;
    std::vector<std::string> result;
    for (auto preset : presets) {
        if ((preset->is_system  && !export_system_settings) || preset->is_default)
            continue;
        std::string file = path + "/" + preset->name + ".json";
        if (overwrite == 0) overwrite = 1;
        if (boost::filesystem::exists(file) && overwrite < 2) {
            overwrite = override_confirm(preset->name);
            if (overwrite == 0 || overwrite == 2)
                continue;
        }
        preset->config.save_to_json(file, preset->name, "", preset->version.to_string());
        result.push_back(file);
    }
    return result;
}

// Set the filament preset name. As the name could come from the UI selection box,
// an optional "(modified)" suffix will be removed from the filament name.
void PresetBundle::set_filament_preset(size_t idx, const std::string &name)
{
    if (idx >= filament_presets.size()) {
        BOOST_LOG_TRIVIAL(warning) << boost::format("Warning: set_filament_preset out of range %1% - %2%") % idx % filament_presets.size();
        return;
    }
    const std::string selected = Preset::remove_suffix_modified(name);
    if (has_nozzle_type_parameters(printers.get_edited_preset().config)) {
        NozzleTransactionGuard guard(*this);
        set_filament_preset_impl(idx, selected);
        const bool sources_changed = synchronize_nozzle_type_preset_sources_impl(false);
        synchronize_nozzle_type_filament_mapping();
        if (sources_changed || filament_presets[idx] != guard.saved_filament_presets()[idx] ||
            !project_config.diff(guard.saved_project_config()).empty())
            guard.commit();
    } else {
        set_filament_preset_impl(idx, selected);
    }
}

void PresetBundle::set_filament_preset_impl(size_t idx, const std::string &name)
{
    const std::string selected = Preset::remove_suffix_modified(name);
    if (has_nozzle_type_parameters(printers.get_edited_preset().config)) {
        const Preset *next = filaments.find_preset(selected, false);
        if (next == nullptr)
            throw ConfigurationError("Filament preset not found: " + selected);
        const Preset *previous = filaments.find_preset(filament_presets[idx], false);
        if (previous == nullptr || (previous->name != next->name &&
            (previous->filament_id.empty() || previous->filament_id != next->filament_id ||
             !previous->is_system || !next->is_system)))
            invalidate_nozzle_mode_selection_snapshots();
    }
    if (filament_presets[idx] != selected) {
        if (auto *pending = project_config.option<ConfigOptionBools>("filament_replacement_pending");
            pending && idx < pending->size())
            pending->values[idx] = false;
    }
    filament_presets[idx] = selected;
    mixed_filaments.set_physical_filament_materials(mixed_filament_materials(*this));
    if (const auto *colors = project_config.option<ConfigOptionStrings>("filament_colour"))
        mixed_filaments.refresh_display_colors(colors->values);
}

bool PresetBundle::apply_filament_selections(const std::vector<std::string> &names,
                                            const std::vector<std::string> &colors)
{
    if (names.empty() || names.size() != colors.size())
        throw ConfigurationError("Filament selections require one color per material");
    if (names.size() > std::numeric_limits<unsigned int>::max())
        throw ConfigurationError("Too many filament selections");

    std::vector<std::string> selected_names;
    selected_names.reserve(names.size());
    for (const std::string &name : names) {
        const std::string selected = Preset::remove_suffix_modified(name);
        if (filaments.find_preset(selected, false) == nullptr)
            throw ConfigurationError("Filament preset not found: " + selected);
        selected_names.push_back(selected);
    }
    const auto *current_colors = project_config.option<ConfigOptionStrings>("filament_colour");
    if (current_colors == nullptr)
        throw ConfigurationError("Missing project filament colors");
    const std::vector<std::string> old_colors = current_colors->values;
    const bool selections_changed = selected_names != filament_presets;
    const bool colors_changed = old_colors != colors;
    if (!selections_changed && !colors_changed)
        return false;

    // Resolve the entire device snapshot before replacing any live configuration.
    PresetBundle prepared(*this);
    const size_t old_count = filament_presets.size();
    const bool count_changed = old_count != selected_names.size();
    const auto old_editor = std::find(filament_presets.begin(), filament_presets.end(), filaments.get_selected_preset_name());
    const size_t editor_slot = old_editor == filament_presets.end() ? 0 : size_t(std::distance(filament_presets.begin(), old_editor));
    if (count_changed) {
        auto multi_colors = prepared.ams_multi_color_filment;
        multi_colors.resize(selected_names.size());
        if (!prepared.apply_filament_count_transaction(selected_names, colors, multi_colors))
            throw ConfigurationError("Cannot update the material palette for the selected filaments");
    }
    if (selections_changed)
        for (size_t slot = 0; slot < selected_names.size(); ++slot)
            prepared.set_filament_preset_impl(slot, selected_names[slot]);

    prepared.project_config.option<ConfigOptionStrings>("filament_colour")->values = colors;
    auto *multi_colors = prepared.project_config.option<ConfigOptionStrings>("filament_multi_colour");
    auto *color_types = prepared.project_config.option<ConfigOptionStrings>("filament_colour_type");
    multi_colors->values.resize(colors.size());
    color_types->values.resize(colors.size(), "1");
    for (size_t slot = 0; slot < colors.size(); ++slot) {
        if (slot >= old_count || slot >= old_colors.size() || old_colors[slot] != colors[slot]) {
            multi_colors->values[slot] = colors[slot];
            color_types->values[slot] = "1";
            if (slot < prepared.ams_multi_color_filment.size())
                prepared.ams_multi_color_filment[slot].clear();
        }
    }

    bool sources_changed = false;
    const bool typed = has_nozzle_type_parameters(prepared.printers.get_edited_preset().config);
    if (selections_changed && typed) {
        sources_changed = prepared.synchronize_nozzle_type_preset_sources_impl(false);
        prepared.synchronize_nozzle_type_filament_mapping();
    }
    // Typed editors keep their edits in the source cache when their slot disappears.
    // Ordinary multi-material editors retain their current unsaved changes.
    if (selections_changed && typed && std::find(prepared.filament_presets.begin(), prepared.filament_presets.end(),
                                                 prepared.filaments.get_selected_preset_name()) == prepared.filament_presets.end()) {
        const std::string &editor_name = prepared.filament_presets[std::min(editor_slot, prepared.filament_presets.size() - 1)];
        prepared.select_nozzle_type_preset(prepared.filaments, editor_name, prepared.m_nozzle_filament_edits);
    }
    if (!typed && prepared.filament_presets.size() == 1 &&
        prepared.filaments.get_selected_preset_name() != prepared.filament_presets.front()) {
        // The ordinary single-material runtime reads the edited preset directly.
        // A device update cannot silently discard its outstanding parameter edits.
        if (prepared.filaments.current_is_dirty())
            throw ConfigurationError("Save or discard the current filament changes before syncing a different single material");
        const auto &presets = prepared.filaments.get_presets();
        const auto selected = std::find_if(presets.begin(), presets.end(), [&](const Preset &preset) {
            return preset.name == prepared.filament_presets.front();
        });
        if (selected == presets.end())
            throw ConfigurationError("Cannot select filament editor: " + prepared.filament_presets.front());
        prepared.filaments.select_preset(size_t(std::distance(presets.begin(), selected)));
    }
    if (!count_changed && colors_changed) {
        prepared.mixed_filaments.refresh_display_colors(colors);
    }

    const bool changed = sources_changed || filament_presets != prepared.filament_presets ||
        !project_config.diff(prepared.project_config).empty() || ams_multi_color_filment != prepared.ams_multi_color_filment;
    if (changed) {
        *this = prepared;
        m_last_filament_id_remap = std::move(prepared.m_last_filament_id_remap);
        m_last_filament_palette_append = prepared.m_last_filament_palette_append;
    }
    return changed;
}

void PresetBundle::set_default_suppressed(bool default_suppressed)
{
    prints.set_default_suppressed(default_suppressed);
    filaments.set_default_suppressed(default_suppressed);
    sla_prints.set_default_suppressed(default_suppressed);
    sla_materials.set_default_suppressed(default_suppressed);
    printers.set_default_suppressed(default_suppressed);
}

void PresetBundle::update_mixed_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                                  size_t old_num_filaments,
                                                  size_t new_num_filaments)
{
    build_filament_id_remap(old_mixed, old_num_filaments, new_num_filaments, false, 0u, -1);
}

void PresetBundle::build_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                           size_t old_num_filaments,
                                           size_t new_num_filaments,
                                           bool deleting_filament,
                                           unsigned int deleted_filament_id,
                                           int replace_filament_id)
{
    m_last_filament_id_remap.clear();
    m_last_filament_palette_append = {};
    
    auto canonical_pair = [](unsigned int a, unsigned int b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };

    // Collect old allocated mixed-filament slots. Incomplete rows are disabled
    // for slicing but retain their stable virtual ID until explicitly deleted.
    std::map<uint64_t, unsigned int> old_stable_id_to_virtual_id;
    std::map<std::pair<unsigned int, unsigned int>, std::vector<unsigned int>> old_pair_to_ids;
    unsigned int next_virtual_id = unsigned(old_num_filaments + 1);

    for (const auto &mf : old_mixed) {
        if (!mf.occupies_virtual_slot())
            continue;
        unsigned int old_virtual_id = next_virtual_id++;
        if (mf.stable_id != 0)
            old_stable_id_to_virtual_id.emplace(mf.stable_id, old_virtual_id);
        if (mf.component_a != 0 && mf.component_b != 0 &&
            (mf.component_a != mf.component_b || mf.is_single_component()) &&
            !mf.has_missing_component())
            old_pair_to_ids[canonical_pair(mf.component_a, mf.component_b)].push_back(old_virtual_id);
    }
    const size_t old_virtual_count = next_virtual_id - (old_num_filaments + 1);

    std::unordered_map<uint64_t, unsigned int> new_stable_id_to_virtual_id;
    std::map<std::pair<unsigned int, unsigned int>, std::vector<unsigned int>> new_pair_to_ids;
    next_virtual_id = unsigned(new_num_filaments + 1);
    
    for (const auto &mf : this->mixed_filaments.mixed_filaments()) {
        if (!mf.occupies_virtual_slot())
            continue;
        if (mf.stable_id != 0)
            new_stable_id_to_virtual_id.emplace(mf.stable_id, next_virtual_id);
        if (mf.component_a != 0 && mf.component_b != 0 &&
            (mf.component_a != mf.component_b || mf.is_single_component()) &&
            !mf.has_missing_component())
            new_pair_to_ids[canonical_pair(mf.component_a, mf.component_b)].push_back(next_virtual_id);
        ++next_virtual_id;
    }

    std::map<std::pair<unsigned int, unsigned int>, size_t> used_per_pair;
    size_t stable_id_hits = 0;
    size_t fallback_pair_hits = 0;
    size_t missing_hits = 0;

    // Build remap table for all old IDs (physical + virtual mixed).
    // remap[i] corresponds to old filament ID (i+1); value 0 means "clear to NONE".
    const size_t old_total = old_num_filaments + old_virtual_count;
    for (unsigned int old_id = 1; old_id <= unsigned(old_total); ++old_id) {
        if (deleting_filament && old_id == deleted_filament_id) {
            if (replace_filament_id >= 0) {
                // Merge: resolve a mixed replacement by stable identity because
                // disabling other incomplete rows may shift its virtual ID by
                // more than the removed physical slot alone.
                const unsigned int old_replace_1based = unsigned(replace_filament_id + 1);
                unsigned int new_replace_1based = 0;
                if (old_replace_1based <= old_num_filaments) {
                    new_replace_1based = old_replace_1based > deleted_filament_id
                        ? old_replace_1based - 1
                        : old_replace_1based;
                } else {
                    for (const auto &[stable_id, virtual_id] : old_stable_id_to_virtual_id) {
                        if (virtual_id != old_replace_1based)
                            continue;
                        const auto new_it = new_stable_id_to_virtual_id.find(stable_id);
                        if (new_it != new_stable_id_to_virtual_id.end())
                            new_replace_1based = new_it->second;
                        break;
                    }
                }
                m_last_filament_id_remap.push_back(new_replace_1based);
            } else {
                // Pure delete: clear
                m_last_filament_id_remap.push_back(0);
            }
            continue;
        }

        unsigned int mapped = old_id;

        if (old_id <= unsigned(old_num_filaments)) {
            // Physical filament IDs use positional identity for batch changes.
            // A truncated tail must map to NONE; retaining old_id here would
            // alias the new FullSpectrum or Texture suffix.
            if (deleting_filament && old_id > deleted_filament_id)
                mapped = old_id - 1;
            else if (!deleting_filament &&
                     old_id > unsigned(new_num_filaments))
                mapped = 0;
            else
                mapped = old_id;
        } else {
            // Virtual (mixed) filament ID
            bool found = false;

            // Try stable_id match first
            for (const auto &[stable_id, virtual_id] : old_stable_id_to_virtual_id) {
                if (virtual_id == old_id) {
                    auto it = new_stable_id_to_virtual_id.find(stable_id);
                    if (it != new_stable_id_to_virtual_id.end()) {
                        mapped = it->second;
                        found = true;
                        ++stable_id_hits;
                        break;
                    }
                }
            }

            // Fallback: try pair match
            if (!found) {
                for (const auto &[pair, ids] : old_pair_to_ids) {
                    auto it = std::find(ids.begin(), ids.end(), old_id);
                    if (it != ids.end()) {
                        size_t idx = std::distance(ids.begin(), it);
                        auto new_it = new_pair_to_ids.find(pair);
                        if (new_it != new_pair_to_ids.end() && idx < new_it->second.size()) {
                            mapped = new_it->second[idx];
                            found = true;
                            ++fallback_pair_hits;
                            break;
                        }
                    }
                }
            }

            if (!found) {
                mapped = 0; // no matching mixed slot in new config -> clear
                ++missing_hits;
            }
        }

        m_last_filament_id_remap.push_back(mapped);
    }

    m_last_filament_palette_append = surface_paint_physical_palette_append(
        old_num_filaments, new_num_filaments, old_virtual_count,
        next_virtual_id - (new_num_filaments + 1u), deleting_filament,
        m_last_filament_id_remap);

    // Log detailed remap content for debugging
    std::string remap_str = "Remap[";
    for (size_t i = 0; i < m_last_filament_id_remap.size() && i < 10; ++i) {
        if (i > 0) remap_str += ", ";
        remap_str += std::to_string(i+1) + "->" + std::to_string(m_last_filament_id_remap[i]);
    }
    if (m_last_filament_id_remap.size() > 10) remap_str += ", ...";
    remap_str += "]";
    BOOST_LOG_TRIVIAL(warning) << "MF_REMAP details: " << remap_str;

    BOOST_LOG_TRIVIAL(warning) << "MF_REMAP preset_bundle"
                            << " old_physical=" << old_num_filaments
                            << " new_physical=" << new_num_filaments
                            << " deleting=" << (deleting_filament ? 1 : 0)
                            << " deleted_id=" << deleted_filament_id
                            << " old_mixed_enabled=" << old_mixed.size()
                            << " new_mixed_enabled=" << this->mixed_filaments.enabled_count()
                            << " stable_id_hits=" << stable_id_hits
                            << " fallback_pair_hits=" << fallback_pair_hits
                            << " missing_hits=" << missing_hits
                            << " remap_size=" << m_last_filament_id_remap.size();
}

std::vector<unsigned int> PresetBundle::consume_last_filament_id_remap(
    SurfacePaintPhysicalPaletteAppend* palette_append)
{
    if (palette_append)
        *palette_append = m_last_filament_palette_append;
    m_last_filament_palette_append = {};
    std::vector<unsigned int> result = std::move(m_last_filament_id_remap);
    m_last_filament_id_remap.clear();
    return result;
}

} // namespace Slic3r
