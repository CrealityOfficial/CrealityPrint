#ifndef slic3r_PresetBundle_hpp_
#define slic3r_PresetBundle_hpp_

#include "Preset.hpp"
#include "LegacyK3Project.hpp"
#include "FilamentCompatibility.hpp"
#include "AppConfig.hpp"
#include "enum_bitmask.hpp"
#include "SurfacePaint/SurfacePaintPaletteAppend.hpp"
#include "MixedFilament.hpp"  // 添加这行
#include "TextureMapping.hpp"

#include <memory>
#include <unordered_map>
#include <array>
#include <boost/filesystem/path.hpp>

#define DEFAULT_USER_FOLDER_NAME "default"
#define BUNDLE_STRUCTURE_JSON_NAME "bundle_structure.json"

#define VALIDATE_PRESETS_SUCCESS                0
#define VALIDATE_PRESETS_PRINTER_NOT_FOUND      1
#define VALIDATE_PRESETS_FILAMENTS_NOT_FOUND    2
#define VALIDATE_PRESETS_MODIFIED_GCODES        3


#define CREALITY_FLUSH_MULTIPLIER 1.3f
#define NORMAL_FLUSH_MULTIPLIER 1.0f

// define an enum class of vendor type
enum VendorType {
    VendorType_Unknown = 0,
    Klipper,
    Marlin,
    Creality,
    Marlin_BBL,
    SPARKX
};

namespace Slic3r {

// Preserve explicit project values across preset and GUI refreshes. Saved
// matrices are authoritative even when their values resemble a default.
bool preserve_project_owned_options(DynamicConfig &destination, const ConfigBase &project);
class Model;

struct NozzleVariantInfo
{
    int              variant_index      = 0;
    std::string      variant_id;
    double           nozzle_diameter    = 0.4;
    NozzleVolumeType nozzle_volume_type = nvtStandard;
    bool             is_default         = false;
    double           min_layer_height   = 0.0;
    double           max_layer_height   = 0.0;
};

// Availability is evaluated for one physical nozzle at a time before merging display rows.
enum class FilamentNozzleAvailability {
    Available,
    NozzleNotInstalled,
    FilamentNotSupported,
    InvalidConfiguration
};

struct FilamentNozzleVariantChoice {
    NozzleVariantInfo variant;
    FilamentNozzleAvailability availability {FilamentNozzleAvailability::InvalidConfiguration};
    std::string diagnostic;
};

// Bundle of Print + Filament + Printer presets.
class PresetBundle
{
public:
    PresetBundle();
    PresetBundle(const PresetBundle &rhs);
    PresetBundle& operator=(const PresetBundle &rhs);

    // Remove all the presets but the "-- default --".
    // Optionally remove all the files referenced by the presets from the user profile directory.
    void            reset(bool delete_files);

    void            setup_directories();
    void            copy_files(const std::string& from);

    struct PresetPreferences {
        std::string printer_model_id;// name of a preferred printer model
        std::string printer_variant; // name of a preferred printer variant
        std::string filament;        // name of a preferred filament preset
        std::string sla_material;    // name of a preferred sla_material preset
    };

    // Load ini files of all types (print, filament, printer) from Slic3r::data_dir() / presets.
    // Load selections (current print, current filaments, current printer) from config.ini
    // select preferred presets, if any exist
    PresetsConfigSubstitutions load_presets(AppConfig &config, ForwardCompatibilitySubstitutionRule rule,
                                            const PresetPreferences& preferred_selection = PresetPreferences());

    // Apply loaded profiles while preserving project state and unsaved edits.
    // Incompatible changes leave this bundle untouched and return a reason.
    bool apply_profile_update(const PresetBundle &updated, std::string &reason);

    struct PrinterSelection {
        std::string       preset_name;
        std::string       model;
        PrinterTechnology technology {ptFFF};
        bool              type_parameters {false};
        std::vector<NozzleVariantInfo> installed_nozzles;
        std::string       diameter;
        bool              multi_diameter {false};
        bool              project_installation {false};
        bool              embedded {false};

        bool requires_nozzle_reset(const PrinterSelection &target) const;
    };
    PrinterSelection printer_selection(bool capture_installation = false) const;
    bool restore_nozzles_for_new_project(const PrinterSelection &previous, AppConfig &config);

    // Restore startup preferences or select the printer offered by the configuration guide.
    void     load_selections(AppConfig &config, const PresetPreferences& preferred_selection = PresetPreferences());

    // BBS Load user presets
    PresetsConfigSubstitutions load_user_presets(std::string user, ForwardCompatibilitySubstitutionRule rule, bool userConfigPreset = false);
    PresetsConfigSubstitutions load_user_presets(AppConfig &config, std::map<std::string, std::map<std::string, std::string>>& my_presets, ForwardCompatibilitySubstitutionRule rule);
    PresetsConfigSubstitutions import_presets(std::vector<std::string> &files, std::function<int(std::string const &)> override_confirm, ForwardCompatibilitySubstitutionRule rule);
    bool                       import_json_presets(PresetsConfigSubstitutions &            substitutions,
                                                   std::string &                           file,
                                                   std::function<int(std::string const &)> override_confirm,
                                                   ForwardCompatibilitySubstitutionRule    rule,
                                                   int &                                   overwrite,
                                                   std::vector<std::string> &              result);
    struct STOverrideConfirmFile
    {
        std::string fileName;
        std::list<std::string> lstPrinterPreset;
        std::list<std::string> lstFilamentPreset;
        std::list<std::string> lstProcessPreset;
    };
    struct STGetJsonFileInfo
    {
        std::string name          = "";
        int         type          = -1;
        bool        hasSamePreset = false;
    };
    int                       getJsonFileInfo(const std::string& file, STGetJsonFileInfo& stGetJsonFileInfo);
    PresetsConfigSubstitutions import_presets_multifile(std::vector<std::string>&              files,
                                                        std::function<int(const std::list<STOverrideConfirmFile*>&)> override_confirm,
                                              ForwardCompatibilitySubstitutionRule   rule);
    void save_user_presets(AppConfig& config, std::vector<std::string>& need_to_delete_list);
    void remove_users_preset(AppConfig &config, std::map<std::string, std::map<std::string, std::string>> * my_presets = nullptr);
    void update_user_presets_directory(const std::string preset_folder);
    void remove_user_presets_directory(const std::string preset_folder);
    void update_system_preset_setting_ids(std::map<std::string, std::map<std::string, std::string>>& system_presets);

    //BBS: add API to get previous machine
    int validate_presets(const std::string &file_name, DynamicPrintConfig& config, std::set<std::string>& different_gcodes);

    //BBS: add function to generate differed preset for save
    //the pointer should be freed by the caller
    Preset* get_preset_differed_for_save(Preset& preset);
    int get_differed_values_to_update(Preset& preset, std::map<std::string, std::string>& key_values);

    //BBS: get vendor's current version
    Semver get_vendor_profile_version(std::string vendor_name);

    // Vendor (brand) name of the selected printer preset, empty for presets without a system parent.
    std::string get_selected_printer_vendor_name() const;

    // Parameter package version ("showVersion") of the selected printer preset. Reads the vendor's
    // profile_version.json, so call it from the slicing entry point rather than per G-code export.
    std::string get_selected_printer_profile_version() const;

    // Orca: get vendor type
    VendorType get_current_vendor_type();
    // Vendor related handy functions
    bool is_bbl_vendor();
    bool is_cx_vendor();
    // Whether using bbl network for print upload
    bool use_bbl_network();
    // Whether using bbl's device tab
    bool use_bbl_device_tab();

    //BBS: project embedded preset logic
    void migrate_preset_references(DynamicPrintConfig &config) const;
    PresetsConfigSubstitutions load_project_embedded_presets(std::vector<Preset*> project_presets, ForwardCompatibilitySubstitutionRule substitution_rule);
    // Only for a temporary bundle that the caller discards if loading fails.
    PresetsConfigSubstitutions load_project_embedded_presets_in_place(std::vector<Preset*> project_presets, ForwardCompatibilitySubstitutionRule substitution_rule);
    std::vector<Preset*> get_current_project_embedded_presets();
    static bool is_legacy_k3_project(const DynamicPrintConfig &config);
    bool restore_legacy_k3_project(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                   const std::vector<Preset*> &presets, Model *model = nullptr);
    std::unique_ptr<PresetBundle> prepare_legacy_k3_project(const std::string &path, const DynamicPrintConfig &config,
        Semver version, const std::vector<Preset*> &presets, Model *model, const LegacyK3ConflictResolver &resolve,
        LegacyProjectRecovery *recovery = nullptr) const;
    // Construct a native project from local presets and translated, portable design settings.
    std::unique_ptr<PresetBundle> prepare_foreign_nozzle_project(const DynamicPrintConfig &source,
        const DynamicPrintConfig &target, std::vector<size_t> &unresolved_slots) const;
    void restore_nozzle_type_project(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                     const std::vector<Preset*> &presets);
    void restore_nozzle_type_project(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                     const std::vector<Preset*> &presets, const PresetBundle *system_rows);
    const DynamicPrintConfig &nozzle_type_filament_config(const Preset &preset) const;
    void reset_project_embedded_presets();

    //BBS: find printer model
    std::string get_texture_for_printer_model(std::string model_name);
    std::string get_stl_model_for_printer_model(std::string model_name);
    std::string get_hotend_model_for_printer_model(std::string model_name);

    // Export selections (current print, current filaments, current printer) into config.ini
    void            export_selections(AppConfig &config);
    void            remember_single_nozzle_process(AppConfig &config) const;
    void            remember_nozzle_selection(AppConfig &config, bool save_installation);
    std::string     printer_model_identity(const Preset &preset) const;
    double          default_flush_multiplier() const;
    void            load_flush_multiplier(AppConfig &config);
    void            save_flush_multiplier(AppConfig &config);
    void            restore_flush_multiplier_after_project_load(AppConfig &config,
                        const std::string &previous_model, double previous_multiplier);
    void            restore_flush_multiplier_after_project_load(AppConfig &config,
                        const std::string &previous_model, double previous_multiplier, double project_multiplier);
    void            restore_flush_multiplier_after_project_load(AppConfig &config,
                        const std::string &previous_model, double previous_multiplier, double project_multiplier,
                        bool is_native_project);

    // BBS
    bool            set_num_filaments(unsigned int n, std::string new_col = "");
    bool         update_num_filaments(unsigned int to_del_flament_id, int replace_filament_id = -1);
    void            initialize_added_filament_nozzles(size_t first_new_slot);

    unsigned int sync_ams_list(unsigned int & unknowns);
    //BBS: check whether this is the only edited filament
    bool is_the_only_edited_filament(unsigned int filament_index);

    // Orca: update selected filament and print
    void           restore_printer_process(AppConfig &config);
    void           update_selections(AppConfig &config);
    void           update_selections(AppConfig &config, bool restore_flush_volumes);
    void set_calibrate_printer(std::string name);

    void set_is_validation_mode(bool mode) { validation_mode = mode; }
    void set_vendor_to_validate(std::string vendor) { vendor_to_validate = vendor; }

    std::set<std::string> get_printer_names_by_printer_type_and_nozzle(const std::string &printer_type, std::string nozzle_diameter_str);
    bool                  check_filament_temp_equation_by_printer_type_and_nozzle_for_mas_tray(const std::string &printer_type,
                                                                                               std::string &      nozzle_diameter_str,
                                                                                               std::string &      setting_id,
                                                                                               std::string &      tag_uid,
                                                                                               std::string &      nozzle_temp_min,
                                                                                               std::string &      nozzle_temp_max,
                                                                                               std::string &      preset_setting_id);

    PresetCollection            prints;
    PresetCollection            sla_prints;
    PresetCollection            filaments;
    PresetCollection            sla_materials;
	PresetCollection& 			materials(PrinterTechnology pt)       { return pt == ptFFF ? this->filaments : this->sla_materials; }
	const PresetCollection& 	materials(PrinterTechnology pt) const { return pt == ptFFF ? this->filaments : this->sla_materials; }
    PrinterPresetCollection     printers;
    PhysicalPrinterCollection   physical_printers;
    // Filament preset names for a multi-extruder or multi-material print.
    // extruders.size() should be the same as printers.get_edited_preset().config.nozzle_diameter.size()
    std::vector<std::string>    filament_presets;
    bool update_filament_presets = true;
    std::vector<std::string> lastFilamentPresets;
    // BBS: ams
    std::map<int, DynamicPrintConfig> filament_ams_list;
    std::vector<std::vector<std::string>> ams_multi_color_filment;
    // Calibrate
    Preset const * calibrate_printer = nullptr;
    std::set<Preset const *> calibrate_filaments;

    // The project configuration values are kept separated from the print/filament/printer preset,
    // they are being serialized / deserialized from / to the .amf, .3mf, .config, .gcode,
    // and they are being used by slicing core.
    DynamicPrintConfig          project_config;

    // FullSpectrum and Texture Mapping intentionally keep independent managers.
    MixedFilamentManager        mixed_filaments;
    TextureMappingManager       texture_mapping;
    TextureMappingGlobalSettings texture_mapping_global_settings;

    // There will be an entry for each system profile loaded,
    // and the system profiles will point to the VendorProfile instances owned by PresetBundle::vendors.
    VendorMap                   vendors;

    struct ObsoletePresets {
        std::vector<std::string> prints;
        std::vector<std::string> sla_prints;
        std::vector<std::string> filaments;
        std::vector<std::string> sla_materials;
        std::vector<std::string> printers;
    };
    ObsoletePresets             obsolete_presets;

    bool                        has_defauls_only() const
        { return prints.has_defaults_only() && filaments.has_defaults_only() && printers.has_defaults_only(); }
    int  get_printer_extruder_count() const;
    bool has_structured_nozzle_variants() const;
    std::vector<NozzleVariantInfo> get_nozzle_variants(size_t physical_extruder_id) const;
    NozzleVariantInfo              get_selected_nozzle_variant(size_t physical_extruder_id) const;
    std::vector<int>               get_selected_nozzle_variant_indices() const;
    bool                           has_mixed_selected_nozzle_variants() const;
    // H2 transactions operate on source presets; physical installation is never changed by a mode switch.
    bool synchronize_nozzle_type_preset_sources();
    void invalidate_nozzle_mode_selection_snapshots();
    // Explicit printer changes only; project loading restores its own nozzle state.
    void reset_project_nozzle_state_for_printer_switch();
    // Session-only return state, separate from persisted project metadata and preset edits.
    void cache_nozzle_printer_switch_state();
    bool restore_nozzle_printer_switch_state(bool restore_preset_selections);
    void revalidate_nozzle_printer_switch_mapping();
    PrinterSwitchEdits capture_printer_switch_edits(Preset::Type type, std::vector<std::string> options) const;
    std::vector<std::string> apply_printer_switch_edits(const std::map<Preset::Type, PrinterSwitchEdits> &edits);
    void cache_nozzle_type_preset_edits(Preset::Type type);
    void restore_nozzle_type_preset_edits(Preset::Type type);
    void forget_nozzle_type_preset_edits(Preset::Type type, const std::string &name);
    bool set_nozzle_diameter_mode(bool multi, const std::string &single_diameter = {}, const std::string &printer_name = {},
                                  const std::vector<NozzleVariantInfo> *physical_nozzles = nullptr,
                                  AppConfig *local_config = nullptr, DynamicPrintConfig *validated_full_config = nullptr);
    // Hardware edits preserve mode and source preset choices; unresolved material assignments remain visible.
    bool set_physical_nozzle_variants(const std::vector<NozzleVariantInfo> &variants);
    // Display all model-supported specifications, including unavailable ones and their reasons.
    std::vector<FilamentNozzleVariantChoice> get_filament_nozzle_variant_choices(size_t filament) const;
    // Installed, supported specifications usable by this material (warnings remain selectable).
    std::vector<NozzleVariantInfo> get_filament_nozzle_variants(size_t filament) const;
    // Additional check for printer-compatible menu candidates. Multi-diameter slots choose their own target.
    bool is_filament_compatible_with_single_diameter(const Preset &preset) const;
    NozzleVariantInfo get_selected_filament_nozzle_variant(size_t filament) const;
    bool set_filament_nozzle_variant(size_t filament, const NozzleVariantInfo &variant,
                                     bool validate_full_config = false,
                                     DynamicPrintConfig *validated_full_config = nullptr);
    // Read-only CFS preview: resolve and validate one material against one installed nozzle.
    const Preset& resolve_device_filament_recipe(const std::string& preset_name, size_t physical_nozzle,
                                                const NozzleVariantInfo& reported) const;
    // Commit a device filament and its selected specification together.
    bool select_device_filament(size_t filament, const std::string& preset_name, const std::string& color,
                                const NozzleVariantInfo* variant = nullptr, int physical_nozzle = -1,
                                DynamicPrintConfig* runtime_config = nullptr);
    const Preset &find_nozzle_type_filament_recipe(const Preset &source, const std::string &diameter) const;
    PresetCompatibilityResult evaluate_preset_compatibility(const Preset &preset, const Preset &printer,
                                                           const Preset *process = nullptr) const;

    FilamentCompatibilityMatrix    filament_compatibility_matrix() const;
    // A single edited preset for the parameter page; nullptr uses project filament slots.
    FilamentCompatibilityMatrix    filament_compatibility_matrix(const DynamicPrintConfig* filament_config) const;
    std::string                    initialize_project_filament_mapping();
    void                           sync_project_filament_mapping_mode();
    bool                           should_preserve_project_filament_mapping() const { return m_preserve_project_filament_mapping; }
    void                           set_preserve_project_filament_mapping(bool preserve) { m_preserve_project_filament_mapping = preserve; }
    bool                           m_preserve_project_filament_mapping { false };
    // Transient import state: resolve missing assignments before slicing.
    bool                           m_project_filament_mapping_pending { false };
    FilamentMapMode                 m_pending_filament_mapping_mode { fmmAutoForSaving };
    std::vector<bool>              get_print_preset_nozzle_compatibility(const Preset &preset, bool hard_limits = false) const;
    bool                            is_print_preset_compatible_with_nozzle_variants(const Preset &preset, bool hard_limits = false) const;

    enum class ConfigPurpose { Runtime, Project };
    DynamicPrintConfig          full_config(ConfigPurpose purpose = ConfigPurpose::Runtime) const;
    // full_config() with the some "useless" config removed.
    DynamicPrintConfig          full_config_secure(ConfigPurpose purpose = ConfigPurpose::Runtime) const;
    // Validate the complete material table carried by a project, including row ownership.
    static bool                 has_project_filament_table(const DynamicPrintConfig &config);


    // Load user configuration and store it into the user profiles.
    // This method is called by the configuration wizard.
    void                        load_config_from_wizard(const std::string &name, DynamicPrintConfig config, Semver file_version, bool is_custom_defined = false)
        { this->load_config_file_config(name, false, std::move(config), file_version, true, is_custom_defined); }

    // Load configuration that comes from a model file containing configuration, such as 3MF et al.
    // This method is called by the Plater.
    void                        load_config_model(const std::string &name, DynamicPrintConfig config, Semver file_version = Semver(), bool isCreality3mf = true)
    {
        // An omitted diameter map must replace the previous project's selections with the empty default.
        if (Preset::printer_technology(config) == ptFFF && !has_nozzle_type_parameters(config))
            config.option<ConfigOptionStrings>("filament_diameter_map", true);
        this->load_config_file_config(name, true, std::move(config), file_version, false, false, isCreality3mf);
    }

    // Load an external config file containing the print, filament and printer presets.
    // Instead of a config file, a G-code may be loaded containing the full set of parameters.
    // In the future the configuration will likely be read from an AMF file as well.
    // If the file is loaded successfully, its print / filament / printer profiles will be activated.
    ConfigSubstitutions         load_config_file(const std::string &path, ForwardCompatibilitySubstitutionRule compatibility_rule);

    // Load a config bundle file, into presets and store the loaded presets into separate files
    // of the local configuration directory.
    // Load settings into the provided settings instance.
    // Activate the presets stored in the config bundle.
    // Returns the number of presets loaded successfully.
    enum LoadConfigBundleAttribute {
        // Save the profiles, which have been loaded.
        SaveImported,
        // Delete all old config profiles before loading.
        ResetUserProfile,
        // Load a system config bundle.
        LoadSystem,
        LoadVendorOnly,
        LoadFilamentOnly,
    };
    using LoadConfigBundleAttributes = enum_bitmask<LoadConfigBundleAttribute>;
    // Load the config bundle based on the flags.
    // Don't do any config substitutions when loading a system profile, perform and report substitutions otherwise.
    /*std::pair<PresetsConfigSubstitutions, size_t> load_configbundle(
        const std::string &path, LoadConfigBundleAttributes flags, ForwardCompatibilitySubstitutionRule compatibility_rule);*/
    //BBS: add json related logic
    std::pair<PresetsConfigSubstitutions, size_t> load_vendor_configs_from_json(
        const std::string &path, const std::string &vendor_name, LoadConfigBundleAttributes flags, ForwardCompatibilitySubstitutionRule compatibility_rule);

    // Export a config bundle file containing all the presets and the names of the active presets.
    //void                        export_configbundle(const std::string &path, bool export_system_settings = false, bool export_physical_printers = false);
    //BBS: add a function to export current configbundle as default
    //void export_current_configbundle(const std::string &path);
    //BBS: add a function to export system presets for cloud-slicer
    //void export_system_configs(const std::string &path);
    std::vector<std::string> export_current_configs(const std::string &path, std::function<int(std::string const &)> override_confirm,
        bool include_modify, bool export_system_settings = false);

    // Enable / disable the "- default -" preset.
    void                        set_default_suppressed(bool default_suppressed);

    // Set the filament preset name. As the name could come from the UI selection box,
    // an optional "(modified)" suffix will be removed from the filament name.
    void                        set_filament_preset(size_t idx, const std::string &name);
    // Apply a complete device selection in one transaction. No change keeps live references valid.
    bool apply_filament_selections(const std::vector<std::string> &names, const std::vector<std::string> &colors);

    // Read out the number of extruders from an active printer preset,
    // update size and content of filament_presets.
    void migrate_flush_volume_matrix_for_nozzle_count_change(size_t old_nozzle_count, size_t new_nozzle_count);
    void update_multi_material_filament_presets(size_t to_delete_filament_id = size_t(-1), size_t old_num_filaments_override = 0, int replace_filament_id = -1);

    // Update mixed filament ID remap when physical filaments change
    void update_mixed_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                        size_t old_num_filaments,
                                        size_t new_num_filaments);
    
    // Build filament ID remap for painted facet data
    void build_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                 size_t old_num_filaments,
                                 size_t new_num_filaments,
                                 bool deleting_filament,
                                 unsigned int deleted_filament_id,
                                 int replace_filament_id = -1);
    
    // Consume the remap together with its strictly qualified physical-append context.
    std::vector<unsigned int> consume_last_filament_id_remap(
        SurfacePaintPhysicalPaletteAppend* palette_append = nullptr);

    // Update the is_compatible flag of all print and filament presets depending on whether they are marked
    // as compatible with the currently selected printer (and print in case of filament presets).
    // Also updates the is_visible flag of each preset.
    // If select_other_if_incompatible is true, then the print or filament preset is switched to some compatible
    // preset if the current print or filament preset is not compatible.
    void                        update_compatible(PresetSelectCompatibleType select_other_print_if_incompatible, PresetSelectCompatibleType select_other_filament_if_incompatible,
                                                  bool switching_fff_model = false);
    void                        update_compatible(PresetSelectCompatibleType select_other_if_incompatible) { this->update_compatible(select_other_if_incompatible, select_other_if_incompatible); }

    // Set the is_visible flag for printer vendors, printer models and printer variants
    // based on the user configuration.
    // If the "vendor" section is missing, enable all models and variants of the particular vendor.
    void                        load_installed_printers(const AppConfig &config);

    void load_user_printer_state(const AppConfig &config);

    const std::string&          get_preset_name_by_alias(const Preset::Type& preset_type, const std::string& alias) const;
    std::string                 get_preset_display_name_with_material_alias(const Preset::Type& preset_type, const Preset& preset) const;
    std::string                 get_filament_preset_name_by_material_alias(const std::string& alias) const;

    const int                   get_required_hrc_by_filament_type(const std::string& filament_type) const;
    // Save current preset of a provided type under a new name. If the name is different from the old one,
    // Unselected option would be reverted to the beginning values
    //BBS: add project embedded preset logic
    void                        save_changes_for_preset(const std::string& new_name, Preset::Type type, const std::vector<std::string>& unselected_options, bool save_to_project = false);

    std::pair<PresetsConfigSubstitutions, std::string> load_system_models_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule);
    std::pair<PresetsConfigSubstitutions, std::string> load_system_filaments_json(ForwardCompatibilitySubstitutionRule compatibility_rule);
    VendorProfile                                      get_custom_vendor_models() const;

    //BBS: add BBL as default
    static const char *BBL_BUNDLE;
	static const char *BBL_DEFAULT_PRINTER_MODEL;
	static const char *BBL_DEFAULT_PRINTER_VARIANT;
	static const char *BBL_DEFAULT_FILAMENT;

    static std::array<Preset::Type, 3>  types_list(PrinterTechnology pt) {
        if (pt == ptFFF)
            return  { Preset::TYPE_PRINTER, Preset::TYPE_PRINT, Preset::TYPE_FILAMENT };
        return      { Preset::TYPE_PRINTER, Preset::TYPE_SLA_PRINT, Preset::TYPE_SLA_MATERIAL };
    }

    // Orca: for validation only
    bool has_errors() const
    {
        if (m_errors != 0 || printers.m_errors != 0 || filaments.m_errors != 0 || prints.m_errors != 0)
            return true;
        return false;
    }

    inline bool machine_is_belt() 
    {
        return m_has_project_def ? m_is_belt_project : m_is_belt_preset;
    }

    void set_project_machine_is_belt(bool value)
    {
        m_has_project_def = true;
        m_is_belt_project = value;
        project_config.set_key_value("machine_is_belt", new ConfigOptionBool(value));
    }

    void clear_project_machine_is_belt()
    {
        m_has_project_def = false;
        m_is_belt_project = false;
        project_config.erase("machine_is_belt");
    }

public:
    std::string m_curPrinterPresetName  = "";
    std::string m_curFilamentPresetName = "";
    std::string m_curProcessPresetName  = "";
    bool m_is_belt_preset { false };
    bool m_has_project_def { false };
    bool m_is_belt_project { false };

private:
    //std::pair<PresetsConfigSubstitutions, std::string> load_system_presets(ForwardCompatibilitySubstitutionRule compatibility_rule);
    //BBS: add json related logic
    std::pair<PresetsConfigSubstitutions, std::string> load_system_presets_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule);
    // Merge one vendor's presets with the other vendor's presets, report duplicates.
    std::vector<std::string>    merge_presets(PresetBundle &&other);
    // Update renamed_from and alias maps of system profiles.
    void 						update_system_maps();

    bool load_selections(AppConfig &config, const PresetPreferences &preferred_selection, const PrinterSelection *previous_printer,
                         const PresetBundle *previous_bundle);
    void load_filament_slots_from_config(AppConfig &config, const std::string &printer_name);
    // Set the is_visible flag for filaments and sla materials,
    // apply defaults based on enabled printers when no filaments/materials are installed.
    void                        load_installed_filaments(AppConfig &config);
    void                        load_installed_sla_materials(AppConfig &config);

    void                        sync_project_filament_mapping_count(size_t filament_count);

    // Load print, filament & printer presets from a config. If it is an external config, then the name is extracted from the external path.
    // and the external config is just referenced, not stored into user profile directory.
    // If it is not an external config, then the config will be stored into the user profile directory.
    void                        load_config_file_config(const std::string &name_or_path, bool is_external, DynamicPrintConfig &&config, Semver file_version = Semver(), 
        bool selected = false, bool is_custom_defined = false, bool isCreality3mf = true);
    /*ConfigSubstitutions         load_config_file_config_bundle(
        const std::string &path, const boost::property_tree::ptree &tree, ForwardCompatibilitySubstitutionRule compatibility_rule);*/

    PresetsConfigSubstitutions load_project_embedded_presets_impl(std::vector<Preset*> presets, ForwardCompatibilitySubstitutionRule rule,
                                                                 const PresetBundle &system_rows);
    void load_nozzle_type_project_config(const std::string &path, const DynamicPrintConfig &config, Semver version,
                                         const PresetBundle &system_rows);
    // Complete source presets already owned by the project, independent of session edit caches.
    std::map<std::pair<Preset::Type, std::string>, Preset> m_nozzle_project_sources;
    // A 3MF may supply the installation even when it reuses a local printer preset.
    std::string m_project_nozzle_printer;
    std::vector<NozzleVariantInfo> resolve_nozzle_installation(const std::string &saved) const;
    class NozzleTransactionGuard;
    bool stage_physical_nozzle_variants(const std::vector<NozzleVariantInfo> &variants);
    void complete_installed_nozzle_type_rows();
    void activate_extruder_mode(bool multi);
    bool synchronize_nozzle_type_preset_sources_impl(bool strict_recipes);
    void synchronize_nozzle_type_filament_mapping();
    unsigned int sync_ams_list_impl(unsigned int &unknowns);
    void set_filament_preset_impl(size_t idx, const std::string &name);
    void set_filament_nozzle_variant_impl(size_t filament, const NozzleVariantInfo &variant);
    const Preset *try_find_nozzle_type_printer(const std::string &diameter, bool multi) const;
    const Preset &find_nozzle_type_printer(const std::string &diameter, bool multi) const;
    void project_nozzle_retraction_lengths(DynamicPrintConfig &runtime) const;
    const DynamicPrintConfig &nozzle_type_preset_config(const Preset &preset) const;
    PresetCompatibilityResult evaluate_nozzle_type_source_compatibility(const DynamicPrintConfig &config,
                                                                       const Preset &printer, bool source_is_default) const;
    bool nozzle_type_source_matches_printer(const DynamicPrintConfig &config, const std::string &name) const;
    const Preset *preferred_nozzle_process(const Preset &printer, AppConfig *local_config = nullptr) const;
    bool nozzle_type_recipe_matches(const Preset &recipe, const std::string &diameter) const;
    const Preset *find_nozzle_type_filament_recipe_if_available(const Preset &source, const std::string &diameter) const;
    void select_nozzle_type_preset(PresetCollection &collection, const std::string &name,
                                  std::map<std::string, DynamicPrintConfig> &edits);
    struct NozzlePrinterSwitchState {
        DynamicPrintConfig selections;
        std::string metadata;
        std::set<std::pair<Preset::Type, std::string>> sources;
        bool preserve_mapping = false;
    };
    std::map<std::pair<std::string, std::string>, NozzlePrinterSwitchState> m_nozzle_printer_switch_states;
    std::map<std::string, DynamicPrintConfig> m_nozzle_printer_edits;
    // An untagged K3 0.4 source serves both modes. The active edit stays in the normal preset cache.
    struct ExtruderModeDraft {
        bool active_multi;
        DynamicPrintConfig inactive;
    };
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

    DynamicPrintConfig          full_fff_config(ConfigPurpose purpose) const;
    DynamicPrintConfig          full_sla_config() const;

    // Orca: used for validation only
    bool validation_mode = false;
    std::string vendor_to_validate = ""; 
    int m_errors = 0;
    bool m_isCrealityPrinter = false;
    bool m_isCrealityFilament = false;
    
    // A detached workspace for count changes only, with no preset catalogues.
    struct FilamentCountTransaction {};
    PresetBundle(FilamentCountTransaction, const PresetBundle &source);

    // Atomically applies a physical-filament count change. Runtime IDs for
    // FullSpectrum and Texture suffixes are rebuilt by stable identity.
    bool apply_filament_count_transaction(
        const std::vector<std::string>              &new_filament_presets,
        const std::vector<std::string>              &new_filament_colors,
        const std::vector<std::vector<std::string>> &new_ams_multi_colors,
        size_t deleted_filament_index = size_t(-1),
        int    replacement_filament_index = -1);

    // Last filament ID remap table (old_id -> new_id)
    std::vector<unsigned int> m_last_filament_id_remap;
    SurfacePaintPhysicalPaletteAppend m_last_filament_palette_append;
};

ENABLE_ENUM_BITMASK_OPERATORS(PresetBundle::LoadConfigBundleAttribute)

} // namespace Slic3r

#endif /* slic3r_PresetBundle_hpp_ */
