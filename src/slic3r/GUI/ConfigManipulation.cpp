// #include "libslic3r/GCodeSender.hpp"
#include "ConfigManipulation.hpp"
#include "PrimeTowerOptions.hpp"
#include "NoTowerOptions.hpp"
#include "I18N.hpp"
#include "GUI_App.hpp"
#include "GUI.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "MsgDialog.hpp"
#include "Plater.hpp"
#include "PartPlate.hpp"
#include "Tab.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "libslic3r/FDM/MachineVender.hpp"
#include "libslic3r/FDM/WipeTowerPolicy.hpp"

#include <algorithm>
#include <cmath>
#include <wx/msgdlg.h>

namespace Slic3r {
namespace GUI {


static bool has_effective_sparse_infill(const DynamicPrintConfig* config)
{
    const auto* sparse_density = config->option<ConfigOptionPercent>("sparse_infill_density");
    if (sparse_density != nullptr && sparse_density->value > 0.)
        return true;

    const auto* sparse_pattern = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern");
    if (sparse_pattern == nullptr || sparse_pattern->value != ipField)
        return false;

    const auto* field_density = config->option<ConfigOptionPercent>("interior_coefficient");
    return field_density != nullptr && field_density->value > 0.;
}

void ConfigManipulation::apply(DynamicPrintConfig* config, DynamicPrintConfig* new_config)
{
    bool modified = false;
    m_applying_keys = config->diff(*new_config);
    for (auto opt_key : m_applying_keys) {
        config->set_key_value(opt_key, new_config->option(opt_key)->clone());
        modified = true;
    }
    if (modified && load_config != nullptr)
        load_config();
    m_applying_keys.clear();
}

// The top/bottom shell keeps growing until both the layer count and the thickness criteria are
// satisfied (see PrintObject::discover_vertical_shells), so the shell that really gets printed is
// the larger of the two. A zero thickness disables the thickness criterion.
static int effective_shell_layers(const DynamicPrintConfig *config, const char *layers_key, const char *thickness_key)
{
    const int shell_layers = config->opt_int(layers_key);
    if (shell_layers <= 0)
        return 0;
    const double thickness    = config->opt_float(thickness_key);
    const double layer_height = config->opt_float("layer_height");
    // Mirrors the "print_z difference < thickness - EPSILON" test the slicer uses to stop growing.
    const int    layers_from_thickness = (thickness > EPSILON && layer_height > EPSILON) ?
        int(std::ceil((thickness - EPSILON) / layer_height)) : 0;
    return std::max(shell_layers, layers_from_thickness);
}

// Painted top/bottom color is projected into the shell layer by layer, so a penetration deeper
// than the printed shell would color the sparse infill and fail to print.
// Use the actual printed shell depth, which is the larger of the configured layer count and the
// thickness-derived layer count.
void ConfigManipulation::check_color_penetration_layers(DynamicPrintConfig *config, const std::string &edited_key)
{
    struct ShellSide {
        const char *penetration_key;
        const char *layers_key;
        const char *thickness_key;
    };
    static const ShellSide shell_sides[] = {
        {"top_color_penetration_layers",    "top_shell_layers",    "top_shell_thickness"},
        {"bottom_color_penetration_layers", "bottom_shell_layers", "bottom_shell_thickness"},
    };

    DynamicPrintConfig new_conf = *config;
    bool               clamped  = false;
    bool               show_dlg = false;
    int                dlg_max_layers = 0;
    wxString           dlg_label;
    for (const ShellSide &side : shell_sides) {
        if (!config->has(side.penetration_key) || !config->has(side.layers_key))
            continue;
        const int max_layers = effective_shell_layers(config, side.layers_key, side.thickness_key);
        // An open top/bottom has no solid shell to penetrate into, leave the value alone.
        if (max_layers <= 0 || config->opt_int(side.penetration_key) <= max_layers)
            continue;
        new_conf.set_key_value(side.penetration_key, new ConfigOptionInt(max_layers));
        clamped = true;
        // Warn on any user edit that breaks the pair, including shrinking the shell.
        if (edited_key == side.penetration_key || edited_key == side.layers_key ||
            edited_key == side.thickness_key || edited_key == "layer_height") {
            show_dlg       = true;
            dlg_max_layers = max_layers;
            dlg_label      = _(print_config_def.get(side.penetration_key)->label);
        }
    }

    if (clamped)
        apply(config, &new_conf);
    if (show_dlg)
        show_error(m_msg_dlg_parent, _L("Value is out of range.") + "\n" +
            GUI::format_wxstr(_L("%1% cannot exceed the shell layers (%2%), otherwise the painted color would "
                                 "reach the sparse infill."),
                              dlg_label, dlg_max_layers));
}

bool ConfigManipulation::resolve_arc_fitting_smoothing_conflict(DynamicPrintConfig* config, const std::string& changed_key)
{
    if (is_msg_dlg_already_exist)
        return false;

    const auto* arc_fitting = config->option<ConfigOptionBool>("enable_arc_fitting");
    const auto* rate_smoothing = config->option<ConfigOptionFloat>("max_volumetric_extrusion_rate_slope");
    const auto* speed_smoothing = config->option<ConfigOptionBool>("smooth_speed_discontinuity_area");
    const bool rate_smoothing_enabled = rate_smoothing != nullptr && rate_smoothing->value > 0.;
    const bool speed_smoothing_enabled = speed_smoothing != nullptr && speed_smoothing->value;
    if (arc_fitting == nullptr || !arc_fitting->value || (!rate_smoothing_enabled && !speed_smoothing_enabled))
        return false;

    const bool explicit_edit = changed_key == "enable_arc_fitting" ||
                               changed_key == "max_volumetric_extrusion_rate_slope" ||
                               changed_key == "smooth_speed_discontinuity_area";
    bool disable_smoothing = changed_key == "enable_arc_fitting";
    is_msg_dlg_already_exist = true;
    ScopeGuard reset_dialog_guard([this] { is_msg_dlg_already_exist = false; });

    const auto append_smoothing_actions = [&](wxString& message) {
        if (rate_smoothing_enabled)
            message += "\n  - " + format_wxstr(_L("Set \"%1%\" to 0 (disabled)"), _L("Extrusion rate smoothing"));
        if (speed_smoothing_enabled)
            message += "\n  - " + format_wxstr(_L("Uncheck \"%1%\""), _L("Smooth speed discontinuity area (Beta)"));
    };

    if (explicit_edit) {
        const wxString winner = disable_smoothing ? _L("Arc fitting") :
            changed_key == "smooth_speed_discontinuity_area" ? _L("Smooth speed discontinuity area (Beta)") :
                                                              _L("Extrusion rate smoothing");
        wxString message = format_wxstr(_L("Enabling \"%1%\" conflicts with the following active settings."), winner);
        message += "\n\n" + _L("To keep the feature you just enabled, Creality Print will make the following changes:");
        if (disable_smoothing)
            append_smoothing_actions(message);
        else
            message += "\n  - " + format_wxstr(_L("Uncheck \"%1%\""), _L("Arc fitting"));
        message += "\n\n" + _L("Apply these changes?");
        MessageDialog dialog(wxGetApp().mainframe, message, _L("Resolve process parameter conflicts"),
                             wxICON_WARNING | wxYES | wxNO);
        dialog.SetEscapeId(wxID_NO);
        // No (including closing the dialog) cancels this enable, leaving the
        // existing feature intact. Do not change either setting before the choice.
        if (dialog.ShowModal() != wxID_YES)
            disable_smoothing = !disable_smoothing;
    } else if (speed_smoothing_enabled) {
        // Imported speed-smoothing conflicts have no edit order. Ask which
        // feature to keep before changing the configuration.
        wxString message = _L("The loaded configuration enables arc fitting together with incompatible smoothing settings.\n\n"
                              "Choose Yes to keep arc fitting and turn off the settings listed below. "
                              "Choose No to keep those settings and turn off arc fitting.");
        append_smoothing_actions(message);
        MessageDialog dialog(wxGetApp().mainframe, message, _L("Resolve process parameter conflicts"),
                             wxICON_WARNING | wxYES | wxNO | wxNO_DEFAULT);
        dialog.SetEscapeId(wxID_NO);
        disable_smoothing = dialog.ShowModal() == wxID_YES;
    }

    DynamicPrintConfig new_config = *config;
    if (disable_smoothing) {
        // Rejecting a smoothing enable only reverts the feature just edited.
        // Keeping arc fitting (including on import) disables both active kinds.
        if (rate_smoothing_enabled && changed_key != "smooth_speed_discontinuity_area")
            new_config.set_key_value("max_volumetric_extrusion_rate_slope", new ConfigOptionFloat(0.));
        if (speed_smoothing_enabled && changed_key != "max_volumetric_extrusion_rate_slope")
            new_config.set_key_value("smooth_speed_discontinuity_area", new ConfigOptionBool(false));
    } else {
        new_config.set_key_value("enable_arc_fitting", new ConfigOptionBool(false));
    }
    apply(config, &new_config);

    if (!explicit_edit && !speed_smoothing_enabled) {
        // Imported conflicts have no last edit to cancel. Preserve the existing
        // compatibility rule: keep smoothing and close arc fitting.
        MessageDialog dialog(wxGetApp().mainframe,
            _L("Arc fitting and extrusion rate smoothing cannot be enabled at the same time. Arc fitting has been turned off."),
            _L("Warning"), wxICON_WARNING | wxOK);
        dialog.ShowModal();
    }
    return true;
}

bool ConfigManipulation::is_applying() const { return is_msg_dlg_already_exist; }

t_config_option_keys const &ConfigManipulation::applying_keys() const
{
    return m_applying_keys;
}

void ConfigManipulation::toggle_field(const std::string &opt_key, const bool toggle, int opt_index /* = -1*/)
{
    if (local_config) {
        if (local_config->option(opt_key) == nullptr) return;
    }
    cb_toggle_field(opt_key, toggle, opt_index);
}

void ConfigManipulation::toggle_line(const std::string& opt_key, const bool toggle)
{
    if (local_config) {
        if (local_config->option(opt_key) == nullptr)
            return;
    }
    if (cb_toggle_line)
        cb_toggle_line(opt_key, toggle);
}

void ConfigManipulation::check_nozzle_recommended_temperature_range(DynamicPrintConfig *config) {
    if (is_msg_dlg_already_exist)
        return;

    int temperature_range_low, temperature_range_high;
    if (!get_temperature_range(config, temperature_range_low, temperature_range_high)) return;

    wxString msg_text;
    bool     need_check = false;
    if (temperature_range_low < 190 || temperature_range_high > 300) {
        msg_text += _L("The recommended minimum temperature is less than 190 degree or the recommended maximum temperature is greater than 300 degree.\n");
        need_check = true;
    }
    if (temperature_range_low > temperature_range_high) {
        msg_text += _L("The recommended minimum temperature cannot be higher than the recommended maximum temperature.\n");
        need_check = true;
    }
    if (need_check) {
        msg_text += _L("Please check.\n");
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        is_msg_dlg_already_exist = false;
    }
}

void ConfigManipulation::check_nozzle_temperature_range(DynamicPrintConfig *config, int index)
{
    if (is_msg_dlg_already_exist)
        return;

    int temperature_range_low, temperature_range_high;
    if (!get_temperature_range(config, temperature_range_low, temperature_range_high)) return;

    if (config->has("nozzle_temperature")) {
        if (config->opt_int("nozzle_temperature", index) < temperature_range_low || config->opt_int("nozzle_temperature", index) > temperature_range_high) {
            wxString msg_text = _(L("Nozzle may be blocked when the temperature is out of recommended range.\n"
                "Please make sure whether to use the temperature to print.\n\n"));
            msg_text += wxString::Format(_L("Recommended nozzle temperature of this filament type is [%d, %d] degree centigrade"), temperature_range_low, temperature_range_high);
            MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
            is_msg_dlg_already_exist = true;
            dialog.ShowModal();
            is_msg_dlg_already_exist = false;
        }
    }
}

void ConfigManipulation::check_nozzle_temperature_initial_layer_range(DynamicPrintConfig* config, int index)
{
    if (is_msg_dlg_already_exist)
        return;

    int temperature_range_low, temperature_range_high;
    if (!get_temperature_range(config, temperature_range_low, temperature_range_high)) return;

    if (config->has("nozzle_temperature_initial_layer")) {
        if (config->opt_int("nozzle_temperature_initial_layer", index) < temperature_range_low ||
            config->opt_int("nozzle_temperature_initial_layer", index) > temperature_range_high)
        {
            wxString msg_text = _(L("Nozzle may be blocked when the temperature is out of recommended range.\n"
                "Please make sure whether to use the temperature to print.\n\n"));
            msg_text += wxString::Format(_L("Recommended nozzle temperature of this filament type is [%d, %d] degree centigrade"), temperature_range_low, temperature_range_high);
            MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
            is_msg_dlg_already_exist = true;
            dialog.ShowModal();
            is_msg_dlg_already_exist = false;
        }
    }
}


void ConfigManipulation::check_filament_max_volumetric_speed(DynamicPrintConfig *config)
{
    if (is_msg_dlg_already_exist)
        return;
    const auto* speeds = config->option<ConfigOptionFloats>("filament_max_volumetric_speed");
    if (speeds == nullptr || std::none_of(speeds->values.begin(), speeds->values.end(),
                                        [](double speed) { return speed < 0.5; }))
        return;

    DynamicPrintConfig new_conf = *config;
    auto* corrected = new_conf.option<ConfigOptionFloats>("filament_max_volumetric_speed");
    for (double& speed : corrected->values)
        if (speed < 0.5)
            speed = 0.5;
    const wxString msg_text = _(L("Too small max volumetric speed.\nReset to 0.5"));
    MessageDialog dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
    is_msg_dlg_already_exist = true;
    dialog.ShowModal();
    apply(config, &new_conf);
    is_msg_dlg_already_exist = false;
}

void ConfigManipulation::check_chamber_temperature(DynamicPrintConfig* config)
{
    const static std::map<std::string, int>recommend_temp_map = {
        {"PLA",45},
        {"PLA-CF",45},
        {"PVA",45},
        {"TPU",50},
        {"PETG",55},
        {"PCTG",55},
        {"PETG-CF",55}
    };
   bool support_chamber_temp_control=GUI::wxGetApp().preset_bundle->printers.get_selected_preset().config.opt_bool("support_chamber_temp_control");
    if (support_chamber_temp_control&&config->has("chamber_temperatures")) {
        std::string filament_type = config->option<ConfigOptionStrings>("filament_type")->get_at(0);
        auto iter = recommend_temp_map.find(filament_type);
        if (iter!=recommend_temp_map.end()) {
            if (iter->second < config->option<ConfigOptionInts>("chamber_temperatures")->get_at(0)) {
                wxString msg_text = wxString::Format(_L("Current chamber temperature is higher than the material's safe temperature,it may result in material softening and clogging.The maximum safe temperature for the material is %d"), iter->second);
                MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
                is_msg_dlg_already_exist = true;
                dialog.ShowModal();
                is_msg_dlg_already_exist = false;
            }
        }
    }
}

// Only explicit layer edits should warn. Project loading also runs print config validation.
void ConfigManipulation::warn_mixed_sublayer_variable_layer(wxWindow* parent)
{
    // Honour the user's prior opt-out before doing any work.
    if (wxGetApp().app_config->get("no_warn_mixed_sublayer_variable_layer") == "1")
        return;

    const auto& print_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    if (!print_config.opt_bool("enable_mixed_color_sublayer"))
        return;

    static bool s_mixed_sublayer_warned = false;
    if (s_mixed_sublayer_warned)
        return;

    MessageDialog dlg(parent,
        _L("Using variable layer height together with mixed color sublayer may result in poor color mixing quality."),
        _L("Warning"), wxICON_WARNING | wxOK);
    dlg.show_dsa_button();
    dlg.ShowModal();
    if (dlg.get_checkbox_state())
        wxGetApp().app_config->set("no_warn_mixed_sublayer_variable_layer", "1");
    s_mixed_sublayer_warned = true;
}

void ConfigManipulation::update_print_fff_config(DynamicPrintConfig* config, const bool is_global_config, const bool is_plate_config)
{
    // #ys_FIXME_to_delete
    //! Temporary workaround for the correct updates of the TextCtrl (like "layer_height"):
    // KillFocus() for the wxSpinCtrl use CallAfter function. So,
    // to except the duplicate call of the update() after dialog->ShowModal(),
    // let check if this process is already started.
    if (is_msg_dlg_already_exist ||
        (wxGetApp().plater() != nullptr && wxGetApp().plater()->is_zaa_ui_normalization_in_progress()))
        return;

    // Intelligent infill conflicts with receiver geometry, not with a missing tower.
    const auto* in_plate_toolchange = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionBool>("prime_tower_toolchange_at_start");
    if (no_tower_model_structure_required(*config, in_plate_toolchange != nullptr && in_plate_toolchange->value) &&
        config->opt_bool("ai_infill")) {
        DynamicPrintConfig new_config = *config;
        new_config.set_key_value("ai_infill", new ConfigOptionBool(false));
        apply(config, &new_config);
    }

    // Loading a preset/project does not carry an individual changed key.
    resolve_arc_fitting_smoothing_conflict(config);
    if (is_global_config && config->opt_bool("enable_arc_fitting")) {
        if (Plater* plater = wxGetApp().plater(); plater != nullptr) {
            // Imported conflicts have no edit order. Preserve global/object ZAA
            // and close arc fitting through the same guarded normalization path.
            const ZaaUiNormalizationRequest request {"enable_arc_fitting", ZaaUiChangeScope::Global, true, true};
            if (plater->apply_zaa_ui_normalization(request, {}, config, false) && load_config != nullptr)
                load_config();
        }
    }

    if (auto *tower_filament = config->option<ConfigOptionInt>("wipe_tower_filament"); tower_filament != nullptr) {
        const size_t physical_count = wxGetApp().preset_bundle->filament_presets.size();
        if (tower_filament->value < 0 || size_t(tower_filament->value) > physical_count) {
            DynamicPrintConfig new_config = *config;
            new_config.set_key_value("wipe_tower_filament", new ConfigOptionInt(0));
            apply(config, &new_config);
        }
    }

    bool is_object_config = (!is_global_config && !is_plate_config);

    // layer_height shouldn't be equal to zero
    auto layer_height = config->opt_float("layer_height");

    if (!std::isfinite(layer_height) || layer_height < EPSILON)
    {
        const wxString msg_text = _(L("Too small layer height.\nReset to 0.2"));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("layer_height", new ConfigOptionFloat(0.2));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // A multi-diameter process is authored against the base preset, even without that nozzle installed.
    const DynamicPrintConfig full_config = wxGetApp().preset_bundle->full_config();
    const bool multi = is_multi_diameter_execution_candidate(full_config);
    const auto *max_layer_heights = full_config.option<ConfigOptionFloats>("max_layer_height");
    const double max_lh = multi ? primary_nozzle_diameter(full_config) :
        (max_layer_heights != nullptr && !max_layer_heights->empty()
            ? *std::max_element(max_layer_heights->values.begin(), max_layer_heights->values.end())
            : 0.0);
    if (max_lh > 0.2 && layer_height > max_lh+ EPSILON)
    {
        const wxString msg_text = wxString::Format(_L("Too large layer height.\nReset to %0.3f"), max_lh);
        MessageDialog dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("layer_height", new ConfigOptionFloat(max_lh));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    //BBS: ironing_spacing shouldn't be too small or equal to zero
    if (config->opt_float("ironing_spacing") < 0.05)
    {
        const wxString msg_text = _(L("Too small ironing spacing.\nReset to 0.1"));
        MessageDialog dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("ironing_spacing", new ConfigOptionFloat(0.1));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (config->option<ConfigOptionFloat>("initial_layer_print_height")->value < EPSILON)
    {
        const wxString msg_text = _(L("Zero initial layer height is invalid.\n\nThe first layer height will be reset to 0.2."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("initial_layer_print_height", new ConfigOptionFloat(0.2));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (abs(config->option<ConfigOptionFloat>("xy_hole_compensation")->value) > 2)
    {
        const wxString msg_text = _(L("This setting is only used for model size tunning with small value in some cases.\n"
                                      "For example, when model size has small error and hard to be assembled.\n"
                                      "For large size tuning, please use model scale function.\n\n"
                                      "The value will be reset to 0."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("xy_hole_compensation", new ConfigOptionFloat(0));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (abs(config->option<ConfigOptionFloat>("xy_contour_compensation")->value) > 2)
    {
        const wxString msg_text = _(L("This setting is only used for model size tunning with small value in some cases.\n"
                                      "For example, when model size has small error and hard to be assembled.\n"
                                      "For large size tuning, please use model scale function.\n\n"
                                      "The value will be reset to 0."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("xy_contour_compensation", new ConfigOptionFloat(0));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (config->option<ConfigOptionFloat>("elefant_foot_compensation")->value > 1)
    {
        const wxString msg_text = _(L("Too large elefant foot compensation is unreasonable.\n"
                                      "If really have serious elephant foot effect, please check other settings.\n"
                                      "For example, whether bed temperature is too high.\n\n"
                                      "The value will be reset to 0."));
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist = true;
        dialog.ShowModal();
        new_conf.set_key_value("elefant_foot_compensation", new ConfigOptionFloat(0));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    double sparse_infill_density = config->option<ConfigOptionPercent>("sparse_infill_density")->value;
    auto timelapse_type = config->opt_enum<TimelapseType>("timelapse_type");

    DynamicPrintConfig *global_config = &wxGetApp().preset_bundle->prints.get_edited_preset().config;
    bool plate_spiral_mode = false;
    if (is_global_config && wxGetApp().plater() != nullptr) {
        for (auto *plate : wxGetApp().plater()->get_partplate_list().get_plate_list()) {
            if (plate->config()->has("spiral_mode") && plate->config()->opt_bool("spiral_mode"))
                plate_spiral_mode = true;
        }
    }
    wxString spiral_conflict_message;
    bool spiral_conflict_unresolvable = false;
    const ZaaUiNormalizationRequest spiral_request {"spiral_mode", ZaaUiChangeScope::Global, true};
    const bool check_global_spiral_mutex = !is_plate_config && is_global_config &&
                                           config->opt_bool("spiral_mode") &&
                                           wxGetApp().plater() != nullptr;
    if (check_global_spiral_mutex)
        spiral_conflict_message = wxGetApp().plater()->get_zaa_ui_conflict_message(
            spiral_request, {}, config, &spiral_conflict_unresolvable);

    // A lower-scope Scarf setting cannot be disabled safely from the global tab.
    // Reject the newly enabled Spiral vase before evaluating the independent
    // timelapse conflict that may still be caused by an explicit Plate override.
    if (check_global_spiral_mutex && spiral_conflict_unresolvable) {
        // Cover both the rejection dialog and the synchronous load_config()
        // callback. KillFocus/CallAfter may otherwise re-enter this validator
        // while the modal dialog is still open.
        is_msg_dlg_already_exist = true;
        ScopeGuard reset_dialog_guard([this] { is_msg_dlg_already_exist = false; });

        DynamicPrintConfig rejected_conf = *config;
        bool rejected = false;
        wxGetApp().plater()->apply_zaa_ui_normalization(
            spiral_request, {}, &rejected_conf, false, &rejected, true);
        if (rejected) {
            apply(config, &rejected_conf);
            // Continue once with the already captured explicit-Plate state so
            // upstream timelapse handling still runs exactly once.
            spiral_conflict_message.clear();
        }
    }

    const bool timelapse_conflict =
        (config->opt_bool("spiral_mode") || plate_spiral_mode) &&
        (config->opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlSmooth ||
         global_config->opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlSmooth);
    const bool adjust_vase_parameters = !is_plate_config && config->opt_bool("spiral_mode") &&
        !(config->opt_int("wall_loops") == 1 &&
          config->opt_int("top_shell_layers") == 0 &&
          sparse_infill_density == 0 &&
          !config->opt_bool("enable_support") &&
          config->opt_int("enforce_support_layers") == 0 &&
          !config->opt_bool("detect_thin_wall") &&
          !config->opt_bool("overhang_reverse") &&
          config->opt_enum<WallDirection>("wall_direction") == WallDirection::Auto &&
          config->opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlTraditional &&
          !config->opt_bool("z_direction_outwall_speed_continuous"));
    if (!is_plate_config &&
        (timelapse_conflict || adjust_vase_parameters || !spiral_conflict_message.empty()))
    {
        DynamicPrintConfig new_conf = *config;
        const auto answer = show_spiral_mode_settings_dialog(
            is_object_config, spiral_conflict_message,
            is_object_config ? ZaaUiChangeScope::Object : ZaaUiChangeScope::Global);
        bool support = true;
        if (answer == wxID_YES) {
            if (!spiral_conflict_message.empty()) {
                bool rejected = false;
                wxGetApp().plater()->apply_zaa_ui_normalization(
                    spiral_request, {}, &new_conf, false, &rejected, true);
                if (rejected)
                    new_conf.set_key_value("spiral_mode", new ConfigOptionBool(false));
            }
            if (!is_global_config)
                global_config->set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
            if (new_conf.opt_bool("spiral_mode")) {
                new_conf.set_key_value("wall_loops", new ConfigOptionInt(1));
                new_conf.set_key_value("top_shell_layers", new ConfigOptionInt(0));
                new_conf.set_key_value("sparse_infill_density", new ConfigOptionPercent(0));
                new_conf.set_key_value("enable_support", new ConfigOptionBool(false));
                new_conf.set_key_value("enforce_support_layers", new ConfigOptionInt(0));
                new_conf.set_key_value("detect_thin_wall", new ConfigOptionBool(false));
                new_conf.set_key_value("overhang_reverse", new ConfigOptionBool(false));
                new_conf.set_key_value("wall_direction", new ConfigOptionEnum<WallDirection>(WallDirection::Auto));
                new_conf.set_key_value("z_direction_outwall_speed_continuous", new ConfigOptionBool(false));
                sparse_infill_density = 0;
                support = false;
            }
            new_conf.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
            timelapse_type = TimelapseType::tlTraditional;
        }
        else {
            new_conf.set_key_value("spiral_mode", new ConfigOptionBool(false));
            // Preserve the upstream "give up Spiral vase" behavior whenever
            // its timelapse/parameter warning caused this dialog. A dialog
            // caused solely by local ZAA/Scarf must not modify unrelated Plates.
            if ((timelapse_conflict || adjust_vase_parameters) && plate_spiral_mode) {
                for (auto *plate : wxGetApp().plater()->get_partplate_list().get_plate_list()) {
                    if (plate->config()->has("spiral_mode") && plate->config()->opt_bool("spiral_mode"))
                        plate->config()->set_key_value("spiral_mode", new ConfigOptionBool(false));
                }
            }
        }
        apply(config, &new_conf);
        if (!is_global_config && answer == wxID_YES) {
            if (auto *print_tab = wxGetApp().get_tab(Preset::TYPE_PRINT)) {
                print_tab->update_dirty();
                print_tab->reload_config();
            }
        }
        if (cb_value_change) {
            cb_value_change("timelapse_type", int(timelapse_type));
            if (!support) {
                cb_value_change("sparse_infill_density", sparse_infill_density);
                cb_value_change("enable_support", false);
            }
        }
        is_msg_dlg_already_exist = false;
    }
    if (config->opt_bool("alternate_extra_wall") &&
        (config->opt_enum<EnsureVerticalShellThickness>("ensure_vertical_shell_thickness") == evstAll)) {
        wxString msg_text = _(L("Alternate extra wall does't work well when ensure vertical shell thickness is set to All. "));

        if (is_global_config)
            msg_text += "\n\n" + _(L("Change these settings automatically? \n"
                                     "Yes - Change ensure vertical shell thickness to Moderate and enable alternate extra wall\n"
                                     "No  - Dont use alternate extra wall"));
        
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "",
                               wxICON_WARNING | (is_global_config ? wxYES | wxNO : wxOK));
        DynamicPrintConfig new_conf = *config;
        auto answer = dialog.ShowModal();
        if (!is_global_config || answer == wxID_YES) {
            new_conf.set_key_value("ensure_vertical_shell_thickness", new ConfigOptionEnum<EnsureVerticalShellThickness>(evstModerate));
            new_conf.set_key_value("alternate_extra_wall", new ConfigOptionBool(true));
        }
        else {
            new_conf.set_key_value("ensure_vertical_shell_thickness", new ConfigOptionEnum<EnsureVerticalShellThickness>(evstAll));
            new_conf.set_key_value("alternate_extra_wall", new ConfigOptionBool(false));
        }
        apply(config, &new_conf);
    }

    //fix:[#14152]修改选项后，仅置灰，不修改值
    //开启机型参数中的冲刷进擦拭塔选项后，使用的是旧擦拭塔，所需取消他们的勾选
    //bool purge_in_primetower = wxGetApp().preset_bundle->printers.get_edited_preset().config.opt_bool("purge_in_prime_tower");
    //if (purge_in_primetower || timelapse_type == TimelapseType::tlSmooth)
    //{
    //    DynamicPrintConfig new_conf = *config;
    //    new_conf.set_key_value("prime_tower_rib_wall", new ConfigOptionBool(false));
    //    new_conf.set_key_value("prime_tower_skip_points", new ConfigOptionBool(false));
    //    apply(config, &new_conf);
    //}

    // BBS
    int filament_cnt = wxGetApp().preset_bundle->filament_presets.size();
#if 0
    bool has_wipe_tower = filament_cnt > 1 && config->opt_bool("enable_prime_tower");
    if (has_wipe_tower && (config->opt_bool("adaptive_layer_height") || config->opt_bool("independent_support_layer_height"))) {
        wxString msg_text;
        if (config->opt_bool("adaptive_layer_height") && config->opt_bool("independent_support_layer_height")) {
            msg_text = _(L("Prime tower does not work when Adaptive Layer Height or Independent Support Layer Height is on.\n"
                "Which do you want to keep?\n"
                "YES - Keep Prime Tower\n"
                "NO  - Keep Adaptive Layer Height and Independent Support Layer Height"));
        }
        else if (config->opt_bool("adaptive_layer_height")) {
            msg_text = _(L("Prime tower does not work when Adaptive Layer Height is on.\n"
                "Which do you want to keep?\n"
                "YES - Keep Prime Tower\n"
                "NO  - Keep Adaptive Layer Height"));
        }
        else {
            msg_text = _(L("Prime tower does not work when Independent Support Layer Height is on.\n"
                "Which do you want to keep?\n"
                "YES - Keep Prime Tower\n"
                "NO  - Keep Independent Support Layer Height"));
        }

        MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxYES | wxNO);
        is_msg_dlg_already_exist = true;
        auto answer = dialog.ShowModal();

        DynamicPrintConfig new_conf = *config;
        if (answer == wxID_YES) {
            if (config->opt_bool("adaptive_layer_height"))
                 new_conf.set_key_value("adaptive_layer_height", new ConfigOptionBool(false));

            if (config->opt_bool("independent_support_layer_height"))
                new_conf.set_key_value("independent_support_layer_height", new ConfigOptionBool(false));
        }
        else
            new_conf.set_key_value("enable_prime_tower", new ConfigOptionBool(false));

        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // BBS
    if (has_wipe_tower && config->opt_bool("enable_support") && !config->opt_bool("independent_support_layer_height")) {
        double top_gap_raw = config->opt_float("support_top_z_distance");
        //double bottom_gap_raw = config->opt_float("support_bottom_z_distance");
        double top_gap = std::round(top_gap_raw / layer_height) * layer_height;
        //double bottom_gap = std::round(bottom_gap_raw / layer_height) * layer_height;
        if (top_gap != top_gap_raw /* || bottom_gap != bottom_gap_raw*/) {
            DynamicPrintConfig new_conf = *config;
            new_conf.set_key_value("support_top_z_distance", new ConfigOptionFloat(top_gap));
            //new_conf.set_key_value("support_bottom_z_distance", new ConfigOptionFloat(bottom_gap));
            apply(config, &new_conf);

            //wxMessageBox(_L("Support top/bottom Z distance is automatically changed to multiple of layer height."));
        }
    }
#endif

    // Check "enable_support" and "overhangs" relations only on global settings level
    if (is_global_config && config->opt_bool("enable_support")) {
        // Ask only once.
        if (!m_support_material_overhangs_queried) {
            m_support_material_overhangs_queried = true;
            if (!config->opt_bool("detect_overhang_wall")/* != 1*/) {
                //BBS: detect_overhang_wall is setting in develop mode. Enable it directly.
                DynamicPrintConfig new_conf = *config;
                new_conf.set_key_value("detect_overhang_wall", new ConfigOptionBool(true));
                apply(config, &new_conf);
            }
        }
    }
    else {
        m_support_material_overhangs_queried = false;
    }

    if (config->opt_bool("enable_support")) {
        auto   support_type = config->opt_enum<SupportType>("support_type");
        auto   support_style = config->opt_enum<SupportMaterialStyle>("support_style");
        std::set<int> enum_set_normal = { smsDefault, smsGrid, smsSnug };
        std::set<int> enum_set_tree   = { smsDefault, smsTreeSlim, smsTreeStrong, smsTreeHybrid, smsTreeOrganic };
        auto &           set             = is_tree(support_type) ? enum_set_tree : enum_set_normal;
        if (set.find(support_style) == set.end()) {
            DynamicPrintConfig new_conf = *config;
            new_conf.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsDefault));
            apply(config, &new_conf);
        }
    }

    // BBS
    static const char* keys[] = { "support_filament", "support_interface_filament"};
    for (int i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        std::string key = std::string(keys[i]);
        auto* opt = dynamic_cast<ConfigOptionInt*>(config->option(key, false));
        if (opt != nullptr) {
            if (opt->getInt() > filament_cnt) {
                DynamicPrintConfig new_conf = *config;
                new_conf.set_key_value(key, new ConfigOptionInt(0));
                apply(config, &new_conf);
            }
        }
    }

    if (config->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject && config->opt_int("skirt_height") > 1 && config->opt_int("skirt_loops") > 0) {
        const wxString     msg_text = _(L("While printing by Object, the extruder may collide skirt.\nThus, reset the skirt layer to 1 to avoid that."));
        MessageDialog      dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist    = true;
        dialog.ShowModal();
        new_conf.set_key_value("skirt_height", new ConfigOptionInt(1));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    if (config->opt_enum<SeamScarfType>("seam_slope_type") != SeamScarfType::None &&
        config->get_abs_value("seam_slope_start_height") >= layer_height) {
        const wxString     msg_text = _(L("seam_slope_start_height need to be smaller than layer_height.\nReset to 0."));
        MessageDialog      dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        is_msg_dlg_already_exist    = true;
        dialog.ShowModal();
        new_conf.set_key_value("seam_slope_start_height", new ConfigOptionFloatOrPercent(0, false));
        apply(config, &new_conf);
        is_msg_dlg_already_exist = false;
    }

    // Fuzzy skin [Extrusion]/[Combined] modes require the Arachne wall generator.
    // Note: in a DynamicPrintConfig the coEnum options are stored as ConfigOptionEnumGeneric
    // (derived from ConfigOptionInt), NOT as ConfigOptionEnum<T>. A dynamic_cast to
    // ConfigOptionEnum<T>* would therefore always yield nullptr and skip the linkage.
    // Use opt_enum<>() which reads the value through the virtual getInt() and works for both.
    if (config->has("wall_generator") && config->has("fuzzy_skin_mode")) {
        bool have_arachne = config->opt_enum<PerimeterGeneratorType>("wall_generator") == PerimeterGeneratorType::Arachne;
        if (config->opt_enum<FuzzySkinMode>("fuzzy_skin_mode") != FuzzySkinMode::Displacement && !have_arachne) {
            wxString msg_text = _(L("Both [Extrusion] and [Combined] modes of Fuzzy Skin require the Arachne Wall Generator to be enabled."));
            msg_text += "\n\n" + _(L("Change these settings automatically?\n"
                                        "Yes - Enable Arachne Wall Generator\n"
                                        "No  - Disable Arachne Wall Generator and set [Displacement] mode of the Fuzzy Skin"));
            MessageDialog dialog(m_msg_dlg_parent, msg_text, "", wxICON_WARNING | wxYES | wxNO);
            DynamicPrintConfig new_conf = *config;
            is_msg_dlg_already_exist = true;
            auto answer = dialog.ShowModal();
            if (answer == wxID_YES)
                new_conf.set_key_value("wall_generator", new ConfigOptionEnum<PerimeterGeneratorType>(PerimeterGeneratorType::Arachne));
            else 
                new_conf.set_key_value("fuzzy_skin_mode", new ConfigOptionEnum<FuzzySkinMode>(FuzzySkinMode::Displacement));
            apply(config, &new_conf);
            is_msg_dlg_already_exist = false;
        }
    }
}

void ConfigManipulation::apply_null_fff_config(DynamicPrintConfig *config, std::vector<std::string> const &keys, ModelConfigEntries const &configs)
{
    for (auto &k : keys) {
        if (/*k == "adaptive_layer_height" || */ k == "independent_support_layer_height" || k == "enable_support" ||
            k == "detect_thin_wall" || k == "tree_support_adaptive_layer_height")
            config->set_key_value(k, new ConfigOptionBool(true));
        else if (k == "wall_loops")
            config->set_key_value(k, new ConfigOptionInt(0));
        else if (k == "top_shell_layers" || k == "enforce_support_layers")
            config->set_key_value(k, new ConfigOptionInt(1));
        else if (k == "sparse_infill_density") {
            double v = config->option<ConfigOptionPercent>(k)->value;
            for (auto &c : configs) {
                auto o = c.second->get().option<ConfigOptionPercent>(k);
                if (o && o->value > v) v = o->value;
            }
            config->set_key_value(k, new ConfigOptionPercent(v)); // sparse_infill_pattern
        }
        else if (k == "detect_overhang_wall")
            config->set_key_value(k, new ConfigOptionBool(false));
        else if (k == "sparse_infill_pattern")
            config->set_key_value(k, new ConfigOptionEnum<InfillPattern>(ipGrid));
    }
}

void ConfigManipulation::toggle_print_fff_options(DynamicPrintConfig *config, const bool is_global_config)
{
    PresetBundle *preset_bundle  = wxGetApp().preset_bundle;
    const Preset& printer_preset = preset_bundle->printers.get_edited_preset();
    const bool link_no_tower_options = printer_preset.config.has("prime_tower_toolchange_at_start") &&
        printer_preset.config.opt_bool("prime_tower_toolchange_at_start");
    const bool model_no_tower = no_tower_model_structure_required(*config, link_no_tower_options);
    auto gcflavor = preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")->value;
    
    bool have_volumetric_extrusion_rate_slope = config->option<ConfigOptionFloat>("max_volumetric_extrusion_rate_slope")->value > 0;
    float have_volumetric_extrusion_rate_slope_segment_length = config->option<ConfigOptionFloat>("max_volumetric_extrusion_rate_slope_segment_length")->value;
    toggle_field("enable_arc_fitting", true);
    toggle_field("mixed_color_min_sublayer_height", config->opt_bool("enable_mixed_color_sublayer"));
    toggle_line("max_volumetric_extrusion_rate_slope_segment_length", have_volumetric_extrusion_rate_slope);
    toggle_line("extrusion_rate_smoothing_external_perimeter_only", have_volumetric_extrusion_rate_slope);
    if(have_volumetric_extrusion_rate_slope_segment_length < 0.5) {
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value("max_volumetric_extrusion_rate_slope_segment_length", new ConfigOptionFloat(1));
        apply(config, &new_conf);
    }
    
    // Orca: Hide the filter out tiny gaps field when gap fill target is nowhere as no gap fill will be applied.
    bool have_gap_fill = config->opt_enum<GapFillTarget>("gap_fill_target") != gftNowhere;
    toggle_line("filter_out_gap_fill", have_gap_fill);

    
    bool have_perimeters = config->opt_int("wall_loops") > 0;
    for (auto el : { "extra_perimeters_on_overhangs", "ensure_vertical_shell_thickness", "detect_thin_wall", "detect_overhang_wall",
        "seam_position", "staggered_inner_seams", "wall_sequence", "outer_wall_line_width",
        "inner_wall_speed", "outer_wall_speed", "small_perimeter_speed", "small_perimeter_threshold" })
        toggle_field(el, have_perimeters);
    
    const bool detect_narrow_infill = config->opt_bool("detect_narrow_internal_solid_infill");
    toggle_line("detect_floating_vertical_shell", detect_narrow_infill);
    toggle_line("vertical_shell_speed", detect_narrow_infill);

    bool have_infill = has_effective_sparse_infill(config);
    toggle_field("ai_infill", !model_no_tower);
    // sparse_infill_filament uses the same logic as in Print::extruders()
    for (auto el : { "sparse_infill_pattern", "infill_combination", "minimum_sparse_infill_area", "sparse_infill_filament", "infill_anchor_max",
          "infill_shift_step", "infill_rotate_step", "symmetric_infill_y_axis"})//"sparse_infill_rotate_template",
        toggle_line(el, have_infill);
    
	
	    // Infill patterns that support multiline infill.
    InfillPattern pattern = config->opt_enum<InfillPattern>("sparse_infill_pattern");
    bool          has_ai_infill        = config->opt_bool("ai_infill");
    bool          have_multiline_infill_pattern = (!has_ai_infill) &&
                                         (pattern == ipGyroid || pattern == ipGrid || pattern == ipRectilinear || pattern == ipTpmsD ||
                                          pattern == ipTpmsFK || pattern == ipCrossHatch || pattern == ipHoneycomb ||
                                          pattern == ipLateralLattice || pattern == ipLateralHoneycomb ||
                                                  pattern == ipCubic || pattern == ipStars || pattern == ipAlignedRectilinear || pattern == ipLightning || pattern == ip3DHoneycomb || pattern == ipAdaptiveCubic || pattern == ipSupportCubic);
    toggle_line("fill_multiline", have_multiline_infill_pattern);

    toggle_field("sparse_infill_density", pattern != ipLockedZag);
    
    
    
    // If the infill pattern does not support multiline infill, set fill_multiline to 1.
    if (!have_multiline_infill_pattern) {
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value("fill_multiline", new ConfigOptionInt(1));
        apply(config, &new_conf);
    }
	
	
    // Only allow configuration of open anchors if the anchoring is enabled.
    bool has_infill_anchors = have_infill && config->option<ConfigOptionFloatOrPercent>("infill_anchor_max")->value > 0;
    toggle_field("infill_anchor", has_infill_anchors);
    toggle_field("infill_anchor_max", has_infill_anchors);
	
	
    //cross zag
    bool is_cross_zag = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value == InfillPattern::ipCrossZag;
    bool is_locked_zig = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value == InfillPattern::ipLockedZag;
    bool is_zig_zag = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value == InfillPattern::ipZigZag;
    bool is_zag        = is_cross_zag  || is_zig_zag;
    const bool flush_into_skeleton_enabled = config->has("flush_into_skeleton") && config->opt_bool("flush_into_skeleton");

    if (is_zag) {
        toggle_field("infill_anchor", false);
        toggle_field("infill_anchor_max", false);
    }


    //toggle_line("infill_shift_step", is_cross_zag || is_locked_zig);
    toggle_line("infill_shift_step", is_cross_zag);
    
    for (auto el : {"skin_infill_density", "infill_lock_depth", "skin_infill_depth", "skin_infill_line_width",
                    "skeleton_infill_line_width", "skeleton_wipe_line_width", "locked_skin_infill_pattern", "locked_skeleton_infill_pattern"})
        toggle_line(el, is_locked_zig);
    const bool tower_enabled = config->opt_bool("enable_prime_tower");
    toggle_line("skeleton_infill_density", is_locked_zig && tower_enabled);
    toggle_line("minimum_skeleton_infill_density", is_locked_zig && !tower_enabled);
    toggle_field("skin_infill_depth", is_locked_zig && (!tower_enabled || !flush_into_skeleton_enabled));
    toggle_line("skeleton_wipe_line_width", false);

    toggle_line("infill_rotate_step", is_zig_zag);
    toggle_line("symmetric_infill_y_axis", is_zig_zag || is_cross_zag || is_locked_zig);

    bool has_top_solid_infill    = config->opt_int("top_shell_layers") > 0;
    bool has_bottom_solid_infill = config->opt_int("bottom_shell_layers") > 0;
    bool has_solid_infill        = has_top_solid_infill || has_bottom_solid_infill;

    for (auto el : { "infill_direction", "sparse_infill_line_width", "fill_multiline","gap_fill_target","filter_out_gap_fill","infill_wall_overlap",
        "sparse_infill_speed", "bridge_speed", "internal_bridge_speed", "bridge_angle", "internal_bridge_angle",
        "solid_infill_direction", "internal_solid_infill_pattern", "solid_infill_filament",
        })
        toggle_field(el, have_infill || has_solid_infill);
		
		
		
    bool lattice_options = config->opt_enum<InfillPattern>("sparse_infill_pattern") == InfillPattern::ipLateralLattice;
    for (auto el : { "lateral_lattice_angle_1", "lateral_lattice_angle_2"})
        toggle_line(el, lattice_options);

    //Orca: hide rotate template for solid infill if not support
    const auto _sparse_infill_pattern = config->option<ConfigOptionEnum<InfillPattern>>("sparse_infill_pattern")->value;
    //bool       show_sparse_infill_rotate_template = _sparse_infill_pattern == ipRectilinear || _sparse_infill_pattern == ipLine ||
    //                                          _sparse_infill_pattern == ipZigZag || _sparse_infill_pattern == ipCrossZag ||
    //                                          _sparse_infill_pattern == ipLockedZag;

    //toggle_line("sparse_infill_rotate_template", show_sparse_infill_rotate_template);

    //Orca: hide rotate template for solid infill if not support
    const auto _solid_infill_pattern = config->option<ConfigOptionEnum<InfillPattern>>("internal_solid_infill_pattern")->value;
    toggle_line("infill_overhang_angle", config->opt_enum<InfillPattern>("sparse_infill_pattern") == InfillPattern::ipLateralHoneycomb);
	
	
    
    bool has_spiral_vase         = config->opt_bool("spiral_mode");
    toggle_line("zaa_wall_lowering_min_slope", config->opt_bool("zaa_enabled"));
    toggle_line("zaa_slice_plane_offset", config->opt_bool("zaa_enabled"));
    toggle_line("zaa_lock_top_surface_fill_direction", config->opt_bool("zaa_enabled"));
    toggle_line("spiral_mode_smooth", has_spiral_vase);
    toggle_line("spiral_mode_max_xy_smoothing", has_spiral_vase && config->opt_bool("spiral_mode_smooth"));
    toggle_field("z_direction_outwall_speed_continuous", !has_spiral_vase);
    // solid_infill_filament uses the same logic as in Print::extruders()
    for (auto el : { "top_surface_pattern", "bottom_surface_pattern", "internal_solid_infill_pattern", "solid_infill_filament"})
        toggle_field(el, has_solid_infill);

    
    for (auto el : { "infill_direction", "sparse_infill_line_width",
        "sparse_infill_speed", "bridge_speed", "internal_bridge_speed", "bridge_angle","solid_infill_direction", "rotate_solid_infill_direction" })
        toggle_field(el, have_infill || has_solid_infill);
    
    toggle_field("top_shell_thickness", ! has_spiral_vase && has_top_solid_infill);
    toggle_field("bottom_shell_thickness", ! has_spiral_vase && has_bottom_solid_infill);

    toggle_field("wall_direction", !has_spiral_vase);
    
    // Gap fill is newly allowed in between perimeter lines even for empty infill (see GH #1476).
    toggle_field("gap_infill_speed", have_perimeters);
    
    for (auto el : { "top_surface_line_width", "top_surface_speed" })
        toggle_field(el, has_top_solid_infill || (has_spiral_vase && has_bottom_solid_infill));
    
    // todo multi_extruders: the exact filament id
    bool have_default_acceleration = config->opt_float("default_acceleration", 0) > 0;
    
    for (auto el : {"outer_wall_acceleration", "inner_wall_acceleration", "initial_layer_acceleration",
        "top_surface_acceleration", "travel_acceleration", "bridge_acceleration", "sparse_infill_acceleration", "internal_solid_infill_acceleration"})
        toggle_field(el, have_default_acceleration);
    
    bool have_default_jerk = config->opt_float("default_jerk") > 0;
    
    for (auto el : { "outer_wall_jerk", "inner_wall_jerk", "initial_layer_jerk", "top_surface_jerk","travel_jerk", "infill_jerk"})
        toggle_field(el, have_default_jerk);
    
    bool have_skirt = config->opt_int("skirt_loops") > 0;
    toggle_field("skirt_height", have_skirt && config->opt_enum<DraftShield>("draft_shield") != dsEnabled);
    for (auto el : { "skirt_distance", "draft_shield"})
        toggle_field(el, have_skirt);
    
    bool have_brim = (config->opt_enum<BrimType>("brim_type") != btNoBrim);
    toggle_field("brim_object_gap", have_brim);
    bool have_brim_width = (config->opt_enum<BrimType>("brim_type") != btNoBrim) && config->opt_enum<BrimType>("brim_type") != btAutoBrim;
    toggle_field("brim_width", have_brim_width);
    // wall_filament uses the same logic as in Print::extruders()
    toggle_field("wall_filament", have_perimeters || have_brim);
    
    bool have_brim_ear = (config->opt_enum<BrimType>("brim_type") == btEar);
    const auto brim_width = config->opt_float("brim_width");
    // disable brim_ears_max_angle and brim_ears_detection_length if brim_width is 0
    toggle_field("brim_ears_max_angle", brim_width > 0.0f);
    toggle_field("brim_ears_detection_length", brim_width > 0.0f);
    // hide brim_ears_max_angle and brim_ears_detection_length if brim_ear is not selected
    toggle_line("brim_ears_max_angle", have_brim_ear);
    toggle_line("brim_ears_detection_length", have_brim_ear);
    
    // Hide Elephant foot compensation layers if elefant_foot_compensation is not enabled
    toggle_line("elefant_foot_compensation_layers", config->opt_float("elefant_foot_compensation") > 0);
    
    bool have_raft = config->opt_int("raft_layers") > 0;
    bool have_support_material = config->opt_bool("enable_support") || have_raft;
    
    SupportType support_type = config->opt_enum<SupportType>("support_type");
    bool have_support_interface = config->opt_int("support_interface_top_layers") > 0 || config->opt_int("support_interface_bottom_layers") > 0;
    bool have_support_soluble = have_support_material && config->opt_float("support_top_z_distance") == 0;
    auto support_style = config->opt_enum<SupportMaterialStyle>("support_style");
    for (auto el : { "support_style",
        "support_base_pattern_spacing", "support_expansion", "support_angle",
        "support_interface_pattern", "support_interface_top_layers", "support_interface_bottom_layers",
        "bridge_no_support", "max_bridge_length", "support_top_z_distance", "support_bottom_z_distance",
        "support_type", "support_on_build_plate_only", "support_critical_regions_only","support_interface_not_for_body",
        "support_object_xy_distance", "independent_support_layer_height","minimum_support_area","support_xy_overrides_z","ironing_support_layer","tree_hybrid_cross_height","support_object_first_layer_gap","raft_first_layer_density","raft_first_layer_expansion","tree_support_wall_count","tree_support_wall_count_tree","bridge_no_support","support_remove_small_overhang","support_interface_min_area"})
        toggle_field(el, have_support_material);
    toggle_field("support_threshold_angle", have_support_material && is_auto(support_type));
    toggle_field("support_base_pattern_tree", have_support_material && is_tree(support_type) && support_style != smsTreeOrganic);
    toggle_field("support_base_pattern", have_support_material && support_style != smsTreeOrganic && support_style != smsTreeSlim && support_style !=smsTreeStrong);
    toggle_field("tree_support_wall_count", have_support_material && support_style != smsTreeOrganic && support_style != smsTreeSlim && support_style !=smsTreeStrong);
    //toggle_field("support_closing_radius", have_support_material && support_style == smsSnug);
    
    bool support_is_tree = config->opt_bool("enable_support") && is_tree(support_type);
    //&&
    //// use organic as TreeHybrid
    //support_style != smsDefault;

    // settings shared by normal and organic trees
    //for (auto el : {"tree_support_branch_angle", "tree_support_branch_distance", "tree_support_branch_diameter" })
    //    toggle_line(el, support_is_normal_tree);
    //// settings specific to normal trees
    //for (auto el : {"tree_support_wall_count", "tree_support_auto_brim", "tree_support_brim_width", "tree_support_adaptive_layer_height"})
    //    toggle_line(el, support_is_normal_tree);
    //// settings specific to organic trees
    //for (auto el : {"tree_support_branch_angle_organic", "tree_support_branch_distance_organic", "tree_support_branch_diameter_organic","tree_support_angle_slow","tree_support_tip_diameter", "tree_support_top_rate", "tree_support_branch_diameter_angle", "tree_support_branch_diameter_double_wall"})
    //    toggle_line(el, support_is_organic);
    
    //toggle_field("tree_support_brim_width", support_is_tree && !config->opt_bool("tree_support_auto_brim"));
    // non-organic tree support use max_bridge_length instead of bridge_no_support
   
    // hide tree support settings when normal is selected
    for (auto el : {"tree_support_branch_angle", "tree_support_branch_distance", "tree_support_branch_diameter",
                    "tree_support_branch_diameter_angle", "max_bridge_length", "support_base_pattern_tree",
                    "tree_support_wall_count_tree"})
        toggle_line(el, support_is_tree);
    toggle_line("tree_support_organic_validate_repair", support_is_tree);
    toggle_line("support_critical_regions_only", is_auto(support_type) && support_is_tree);

    // tree support use max_bridge_length instead of bridge_no_support
    toggle_line("bridge_no_support", !is_tree(support_type));
    
    for (auto el : { "support_interface_spacing", "support_interface_filament",
        "support_interface_loop_pattern", "support_bottom_interface_spacing" })
        toggle_field(el, have_support_material && have_support_interface);
    
    bool can_ironing_support = have_raft || (have_support_material && config->opt_int("support_interface_top_layers") > 0);
    toggle_field("support_ironing", can_ironing_support);
    bool has_support_ironing = can_ironing_support && config->opt_bool("support_ironing");
    for (auto el : {"support_ironing_pattern", "support_ironing_flow", "support_ironing_spacing"})
        toggle_line(el, has_support_ironing);
    // Orca: Force solid support interface when using support ironing
    toggle_field("support_interface_spacing", have_support_material && have_support_interface && !has_support_ironing);

    bool have_skirt_height = have_skirt &&
    (config->opt_int("skirt_height") > 1 || config->opt_enum<DraftShield>("draft_shield") != dsEnabled);
    toggle_line("support_speed", have_support_material || have_skirt_height);
    toggle_line("support_interface_speed", have_support_material && have_support_interface);
    toggle_line("minimum_support_area", config->opt_bool("support_remove_small_overhang"));

    bool support_is_hybrid_tree = support_is_tree && support_style == smsTreeHybrid;
    toggle_line("tree_hybrid_cross_height", support_is_hybrid_tree);
    bool support_is_normal = config->opt_bool("enable_support") && !is_tree(support_type);
    toggle_line("ironing_support_layer", support_is_normal);
    // BBS
    //toggle_field("support_material_synchronize_layers", have_support_soluble);
    
    toggle_field("inner_wall_line_width", have_perimeters || have_skirt || have_brim);
    toggle_field("support_filament", have_support_material || have_skirt);
    
    toggle_line("raft_contact_distance", have_raft && !have_support_soluble);
    
    //// Orca: Raft, grid, snug and organic supports use these two parameters to control the size & density of the "brim"/flange
    //for (auto el : { "raft_first_layer_expansion", "raft_first_layer_density"})
    //    toggle_field(el, have_support_material && !(support_is_normal_tree && !have_raft));
    
    bool has_ironing = (config->opt_enum<IroningType>("ironing_type") != IroningType::NoIroning);
    for (auto el : { "ironing_pattern", "ironing_flow", "ironing_spacing", "ironing_speed", "ironing_angle" })
        toggle_line(el, has_ironing);
    
    bool have_sequential_printing = (config->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject);
    // for (auto el : { "extruder_clearance_radius", "extruder_clearance_height_to_rod", "extruder_clearance_height_to_lid" })
    //     toggle_field(el, have_sequential_printing);
    toggle_field("print_order", !have_sequential_printing);

    toggle_field("single_extruder_multi_material", !is_BBL_Printer);
    
    auto bSEMM = preset_bundle->printers.get_edited_preset().config.opt_bool("single_extruder_multi_material");

    toggle_line("ooze_prevention", !bSEMM);
    bool have_ooze_prevention = config->opt_bool("ooze_prevention");
    toggle_line("wait_for_temperature_after_toolchange", have_ooze_prevention && !bSEMM);
    toggle_line("standby_temperature_delta", have_ooze_prevention);
    toggle_line("preheat_temperature_delta", have_ooze_prevention);
    toggle_line("preheat_time", have_ooze_prevention);
    int preheat_steps = config->opt_int("preheat_steps");
    toggle_line("preheat_steps", have_ooze_prevention && (preheat_steps > 0));

    // Match the capability used by Print::_make_wipe_tower for multi-nozzle filament changes.
    const auto* filament_nozzle_mapping = printer_preset.config.option<ConfigOptionBool>("support_filament_nozzle_mapping");
    const auto* nozzle_diameters = printer_preset.config.option<ConfigOptionFloats>("nozzle_diameter");
    const bool supports_mapped_filament_changes = filament_nozzle_mapping != nullptr && filament_nozzle_mapping->value &&
                                                 nozzle_diameters != nullptr && nozzle_diameters->values.size() > 1;
    const bool show_flush_options = bSEMM || supports_mapped_filament_changes;
    toggle_line("flush_into_infill", show_flush_options);
    toggle_line("flush_into_objects", show_flush_options);
    toggle_line("flush_into_support", show_flush_options);
    toggle_line("flush_into_skeleton", show_flush_options);

    const auto printer_model = printer_preset.config.opt_string("printer_model");
    bool have_prime_tower = config->opt_bool("enable_prime_tower");
    toggle_field("sparse_infill_pattern", !model_no_tower);
    toggle_field("locked_skin_infill_pattern", !model_no_tower);
    const bool use_creality_tower = !is_BBL_Printer &&
        creality::is_firmwaresoft_mm_printer_from_string(printer_model);
    toggle_line("wipe_tower_filament", use_creality_tower);
    toggle_field("wipe_tower_filament", use_creality_tower && have_prime_tower);
    toggle_line("flush_into_solid_skeleton", !have_prime_tower);
    toggle_line("bottom_fill_flush_layers", model_no_tower);
    toggle_line("top_fill_flush_layers", model_no_tower);
    toggle_line("skeleton_flush_slowdown_speed", model_no_tower);
    for (auto el : {"prime_tower_width", "prime_tower_brim_width", "prime_tower_skip_points", "prime_tower_rib_wall", "prime_tower_enable_framework"})
        toggle_line(el, have_prime_tower);

    const auto enhance_type   = config->opt_enum<PrimeTowerEnhanceType>("prime_tower_enhance_type");
    const bool use_corner_rib = enhance_type == PrimeTowerEnhanceType::pteCornerRib;
    const bool automatic_width = WipeTowerPolicy::automatic_width(
        have_prime_tower, config->opt_bool("prime_tower_rib_wall"), use_corner_rib);
    toggle_field("prime_tower_width", !automatic_width);
    toggle_field("prime_tower_skip_points", true);
    toggle_field("prime_tower_rib_wall", have_prime_tower && !use_corner_rib);

    for (auto el : {"wipe_tower_rotation_angle", "wipe_tower_cone_angle", "wipe_tower_max_purge_speed",
                    "wipe_tower_extra_flow", "wipe_tower_no_sparse_layers"})
        toggle_line(el, have_prime_tower && !is_BBL_Printer);
    toggle_line("wipe_tower_extra_spacing", have_prime_tower && !is_BBL_Printer);
    toggle_line("prime_tower_start_ironing", have_prime_tower && !is_BBL_Printer);
    toggle_line("prime_tower_start_offset", have_prime_tower && !is_BBL_Printer);
    toggle_line("wipe_tower_wipe_before_nozzle_change",
                have_prime_tower && !is_BBL_Printer && !link_no_tower_options &&
                has_independent_nozzle_types(printer_preset.config));

    toggle_line("single_extruder_multi_material_priming", false);
    
    //creality defined prime tower settings
    toggle_line("prime_tower_corner_rib_length", false);
    toggle_line("prime_tower_fillet_wall", false);
    for (auto el : {"prime_tower_enhance_type"})
        toggle_line(el, false);

    //if(have_prime_tower && creality::is_creality_mm_printer_from_string(preset_bundle->printers.get_edited_preset().config.opt_string("printer_model")))
    if(have_prime_tower && !preset_bundle->is_bbl_vendor())
    {
        for (auto el : {"wipe_tower_cone_angle", "prime_volume", "wipe_tower_no_sparse_layers", "prime_tower_width",
         "prime_tower_brim_width", "wipe_tower_rotation_angle", "prime_tower_enhance_type"})
            toggle_line(el, true);

        const auto selected_enhance_type = config->opt_enum<PrimeTowerEnhanceType>("prime_tower_enhance_type");
        bool is_cone = selected_enhance_type == PrimeTowerEnhanceType::pteCone;
        toggle_line("prime_tower_corner_rib_length", use_corner_rib);
        toggle_line("prime_tower_fillet_wall", use_creality_tower && use_corner_rib);
        if(!is_cone)
            toggle_line("wipe_tower_cone_angle", false);
    }
    
    const auto flush_fields = flush_option_availability(*config, link_no_tower_options,
        wxGetApp().preset_bundle->filament_presets.size());
    toggle_field("flush_into_infill", flush_fields.infill);
    toggle_field("flush_into_support", flush_fields.support);
    toggle_field("flush_into_objects", flush_fields.objects);
    toggle_field("flush_into_skeleton", flush_fields.skeleton);
    
    // BBS: MusangKing - Hide "Independent support layer height" option
    //toggle_line("independent_support_layer_height", have_support_material && !have_prime_tower);
    
    bool have_avoid_crossing_perimeters = config->opt_bool("reduce_crossing_wall");
    toggle_line("max_travel_detour_distance", have_avoid_crossing_perimeters);
    
    // todo multi_extruders:
    bool has_overhang_speed = config->opt_bool("enable_overhang_speed", 0);
    for (auto el :
         {"overhang_speed_classic", "overhang_1_4_speed", "overhang_2_4_speed", "overhang_3_4_speed", "overhang_4_4_speed", "overhang_totally_speed"})
        toggle_line(el, has_overhang_speed);
    
    bool has_overhang_speed_classic = config->opt_bool("overhang_speed_classic");
    toggle_line("slowdown_for_curled_perimeters",!has_overhang_speed_classic && has_overhang_speed);

    for (auto el : {"smooth_speed_discontinuity_area", "smooth_coefficient"})
        toggle_line(el, has_overhang_speed_classic && has_overhang_speed);

    toggle_line("smooth_coefficient",
                config->opt_bool("smooth_speed_discontinuity_area") && has_overhang_speed_classic && has_overhang_speed);

    // Creality: appearance under-extrusion accel recovery smoothing
    // Show advanced safe params only when the feature is enabled.
    toggle_field("island_acceleration_multiplier", config->opt_bool("enable_island_detection"));
    const bool has_aue_accel_recovery = config->opt_bool("msao_recovery_enable");
    toggle_line("msao_safe_accel", has_aue_accel_recovery);
    toggle_line("msao_safe_velocity", has_aue_accel_recovery);
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
    bool has_cut_retraction_distance_override = false;
    if (!is_global_config) {
        if (const auto* override_opt = config->option<ConfigOptionBool>("enable_retraction_distance_when_cut_override", false); override_opt != nullptr)
            has_cut_retraction_distance_override = override_opt->value;
    }
    toggle_line("retraction_distance_when_cut_override", has_cut_retraction_distance_override);
#endif // SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT

    //toggle_line("smooth_speed_discontinuity_area", has_overhang_speed_classic && has_overhang_speed);

    //toggle_line("smooth_coefficient", has_overhang_speed_classic && has_overhang_speed);
        
    toggle_line("flush_into_objects", !is_global_config);

    toggle_line("support_interface_not_for_body",config->opt_int("support_interface_filament")&&!config->opt_int("support_filament"));

    // bool has_fuzzy_skin = (config->opt_enum<FuzzySkinType>("fuzzy_skin") != FuzzySkinType::None);
    // for (auto el : { "fuzzy_skin_thickness", "fuzzy_skin_point_distance", "fuzzy_skin_first_layer"})
    //     toggle_line(el, has_fuzzy_skin);
    
    NoiseType fuzzy_skin_noise_type = config->opt_enum<NoiseType>("fuzzy_skin_noise_type");
    toggle_line("fuzzy_skin_scale", fuzzy_skin_noise_type != NoiseType::Classic);
    toggle_line("fuzzy_skin_octaves", fuzzy_skin_noise_type != NoiseType::Classic && fuzzy_skin_noise_type != NoiseType::Voronoi);
    toggle_line("fuzzy_skin_persistence", fuzzy_skin_noise_type == NoiseType::Perlin || fuzzy_skin_noise_type == NoiseType::Billow);

    bool have_arachne = config->opt_enum<PerimeterGeneratorType>("wall_generator") == PerimeterGeneratorType::Arachne;
    for (auto el : { "wall_transition_length", "wall_transition_filter_deviation", "wall_transition_angle",
        "min_feature_size", "min_length_factor", "min_bead_width", "wall_distribution_count", "initial_layer_min_bead_width"})
        toggle_line(el, have_arachne);
    //toggle_field("detect_thin_wall", !have_arachne);
    toggle_line("detect_thin_wall", !have_arachne);
    
    // Orca
    auto is_role_based_wipe_speed = config->opt_bool("role_based_wipe_speed");
    toggle_field("wipe_speed",!is_role_based_wipe_speed);
    
    for (auto el : {"accel_to_decel_enable", "accel_to_decel_factor"})
        toggle_line(el, gcflavor == gcfKlipper);
    if(gcflavor == gcfKlipper)
        toggle_field("accel_to_decel_factor", config->opt_bool("accel_to_decel_enable"));
    
    bool have_make_overhang_printable = config->opt_bool("make_overhang_printable");
    toggle_line("make_overhang_printable_angle", have_make_overhang_printable);
    toggle_line("make_overhang_printable_hole_size", have_make_overhang_printable);
    
    toggle_line("min_width_top_surface", config->opt_bool("only_one_wall_top") || ((config->opt_float("min_length_factor") > 0.5f) && have_arachne)); // 0.5 is default value

    for (auto el : { "hole_to_polyhole_threshold", "hole_to_polyhole_twisted" })
        toggle_line(el, config->opt_bool("hole_to_polyhole"));
    
    bool has_detect_overhang_wall = config->opt_bool("detect_overhang_wall");
    bool has_overhang_reverse     = config->opt_bool("overhang_reverse");
    bool force_wall_direction     = config->opt_enum<WallDirection>("wall_direction") != WallDirection::Auto;
    bool allow_overhang_reverse   = has_detect_overhang_wall && !has_spiral_vase && !force_wall_direction;
    toggle_field("overhang_reverse", allow_overhang_reverse);
    toggle_line("overhang_reverse_threshold", allow_overhang_reverse && has_overhang_reverse);
    toggle_line("overhang_reverse_internal_only", allow_overhang_reverse && has_overhang_reverse);
    bool has_overhang_reverse_internal_only = config->opt_bool("overhang_reverse_internal_only");
    if (has_overhang_reverse_internal_only){
        DynamicPrintConfig new_conf = *config;
        new_conf.set_key_value("overhang_reverse_threshold", new ConfigOptionFloatOrPercent(0,true));
        apply(config, &new_conf);
    }
    toggle_line("timelapse_type", (is_BBL_Printer || is_CX_Printer));


    bool have_small_area_infill_flow_compensation = config->opt_bool("small_area_infill_flow_compensation");
    toggle_line("small_area_infill_flow_compensation_model", have_small_area_infill_flow_compensation);

    
    toggle_field("seam_slope_type", !has_spiral_vase);
    bool has_seam_slope = !has_spiral_vase && config->opt_enum<SeamScarfType>("seam_slope_type") != SeamScarfType::None;
    toggle_line("seam_slope_conditional", has_seam_slope);
    toggle_line("seam_slope_start_height", has_seam_slope);
    toggle_line("seam_slope_entire_loop", has_seam_slope);
    toggle_line("seam_slope_min_length", has_seam_slope);
    toggle_line("seam_slope_steps", has_seam_slope);
    toggle_line("seam_slope_inner_walls", has_seam_slope);
    toggle_line("scarf_joint_speed", has_seam_slope);
    toggle_line("scarf_joint_flow_ratio", has_seam_slope);
    toggle_field("seam_slope_min_length", !config->opt_bool("seam_slope_entire_loop"));
    toggle_line("scarf_angle_threshold", has_seam_slope && config->opt_bool("seam_slope_conditional"));
    toggle_line("scarf_overhang_threshold", has_seam_slope && config->opt_bool("seam_slope_conditional"));

    toggle_line("acceleration_limit_mess", false/*config->opt_bool("acceleration_limit_mess_enable")*/);
    toggle_line("speed_limit_to_height", false/*config->opt_bool("speed_limit_to_height_enable")*/);
	bool use_beam_interlocking = config->opt_bool("interlocking_beam");
    toggle_line("mmu_segmented_region_interlocking_depth", !use_beam_interlocking);
    toggle_line("interlocking_beam_width", use_beam_interlocking);
    toggle_line("interlocking_orientation", use_beam_interlocking);
    toggle_line("interlocking_beam_layer_count", use_beam_interlocking);
    toggle_line("interlocking_depth", use_beam_interlocking);
    toggle_line("interlocking_boundary_avoidance", use_beam_interlocking);
}

void ConfigManipulation::update_print_sla_config(DynamicPrintConfig* config, const bool is_global_config/* = false*/)
{
    double head_penetration = config->opt_float("support_head_penetration");
    double head_width = config->opt_float("support_head_width");
    if (head_penetration > head_width) {
        //wxString msg_text = _(L("Head penetration should not be greater than the head width."));
        wxString msg_text = "Head penetration should not be greater than the head width.";

        //MessageDialog dialog(m_msg_dlg_parent, msg_text, _(L("Invalid Head penetration")), wxICON_WARNING | wxOK);
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "Invalid Head penetration", wxICON_WARNING | wxOK);
        DynamicPrintConfig new_conf = *config;
        if (dialog.ShowModal() == wxID_OK) {
            new_conf.set_key_value("support_head_penetration", new ConfigOptionFloat(head_width));
            apply(config, &new_conf);
        }
    }

    double pinhead_d = config->opt_float("support_head_front_diameter");
    double pillar_d = config->opt_float("support_pillar_diameter");
    if (pinhead_d > pillar_d) {
        //wxString msg_text = _(L("Pinhead diameter should be smaller than the pillar diameter."));
        wxString msg_text = "Pinhead diameter should be smaller than the pillar diameter.";

        //MessageDialog dialog(m_msg_dlg_parent, msg_text, _(L("Invalid pinhead diameter")), wxICON_WARNING | wxOK);
        MessageDialog dialog(m_msg_dlg_parent, msg_text, "Invalid pinhead diameter", wxICON_WARNING | wxOK);

        DynamicPrintConfig new_conf = *config;
        if (dialog.ShowModal() == wxID_OK) {
            new_conf.set_key_value("support_head_front_diameter", new ConfigOptionFloat(pillar_d / 2.0));
            apply(config, &new_conf);
        }
    }
}

void ConfigManipulation::toggle_print_sla_options(DynamicPrintConfig* config)
{
    bool supports_en = config->opt_bool("supports_enable");

    toggle_field("support_head_front_diameter", supports_en);
    toggle_field("support_head_penetration", supports_en);
    toggle_field("support_head_width", supports_en);
    toggle_field("support_pillar_diameter", supports_en);
    toggle_field("support_small_pillar_diameter_percent", supports_en);
    toggle_field("support_max_bridges_on_pillar", supports_en);
    toggle_field("support_pillar_connection_mode", supports_en);
    toggle_field("support_buildplate_only", supports_en);
    toggle_field("support_base_diameter", supports_en);
    toggle_field("support_base_height", supports_en);
    toggle_field("support_base_safety_distance", supports_en);
    toggle_field("support_critical_angle", supports_en);
    toggle_field("support_max_bridge_length", supports_en);
    toggle_field("support_max_pillar_link_distance", supports_en);
    toggle_field("support_points_density_relative", supports_en);
    toggle_field("support_points_minimal_distance", supports_en);

    bool pad_en = config->opt_bool("pad_enable");

    toggle_field("pad_wall_thickness", pad_en);
    toggle_field("pad_wall_height", pad_en);
    toggle_field("pad_brim_size", pad_en);
    toggle_field("pad_max_merge_distance", pad_en);
 // toggle_field("pad_edge_radius", supports_en);
    toggle_field("pad_wall_slope", pad_en);
    toggle_field("pad_around_object", pad_en);
    toggle_field("pad_around_object_everywhere", pad_en);

    bool zero_elev = config->opt_bool("pad_around_object") && pad_en;

    toggle_field("support_object_elevation", supports_en && !zero_elev);
    toggle_field("pad_object_gap", zero_elev);
    toggle_field("pad_around_object_everywhere", zero_elev);
    toggle_field("pad_object_connector_stride", zero_elev);
    toggle_field("pad_object_connector_width", zero_elev);
    toggle_field("pad_object_connector_penetration", zero_elev);
}

int ConfigManipulation::show_spiral_mode_settings_dialog(bool is_object_config, const wxString& conflict_message,
                                                          ZaaUiChangeScope normalization_scope,
                                                          bool spiral_already_enabled)
{
    wxString msg_text = _(L("Spiral mode only works when wall loops is 1, support is disabled, top shell layers is 0, sparse infill density is 0, timelapse type is traditional and smoothing wall speed along Z is false."));
    auto printer_structure_opt = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<PrinterStructure>>("printer_structure");
    if (printer_structure_opt && printer_structure_opt->value == PrinterStructure::psI3) {
        msg_text += _(L(" But machines with I3 structure will not generate timelapse videos."));
    }
    if (!conflict_message.empty())
        msg_text += "\n\n" + conflict_message;
    if (!is_object_config) {
        if (spiral_already_enabled)
            msg_text += "\n\n" + _(L("Apply these changes to keep the object compatible with Spiral vase?\n"
                "Yes - Apply these changes\n"
                "No  - Keep the current object settings"));
        else if (conflict_message.empty())
            msg_text += "\n\n" + _(L("Change these settings automatically? \n"
                "Yes - Change these settings and enable spiral mode automatically\n"
                "No  - Give up using spiral mode this time"));
        else
            msg_text += "\n\n" + _(L("Change these settings automatically? \n"
                "Yes - Apply these changes and enable Spiral vase\n"
                "No  - Give up using Spiral vase this time"));
    }

    Plater* plater = wxGetApp().plater();
    if (plater != nullptr &&
        !plater->try_begin_zaa_ui_normalization("spiral_mode", normalization_scope, nullptr))
        return wxID_NO;
    ScopeGuard reset_normalization_guard([plater] {
        if (plater != nullptr)
            plater->end_zaa_ui_normalization();
    });

    MessageDialog dialog(m_msg_dlg_parent, msg_text, "",
        wxICON_WARNING | (!is_object_config ? wxYES | wxNO : wxOK));
    is_msg_dlg_already_exist = true;
    ScopeGuard reset_dialog_guard([this] { is_msg_dlg_already_exist = false; });
    auto answer = dialog.ShowModal();
    if (is_object_config)
        answer = wxID_YES;
    return answer;
}

bool ConfigManipulation::get_temperature_range(DynamicPrintConfig *config, int &range_low, int &range_high)
{
    bool range_low_exist = false, range_high_exist = false;
    if (config->has("nozzle_temperature_range_low")) {
        range_low       = config->opt_int("nozzle_temperature_range_low", (unsigned int) 0);
        range_low_exist       = true;
    }
    if (config->has("nozzle_temperature_range_high")) {
        range_high       = config->opt_int("nozzle_temperature_range_high", (unsigned int) 0);
        range_high_exist       = true;
    }
    return range_low_exist && range_high_exist;
}


} // GUI
} // Slic3r
