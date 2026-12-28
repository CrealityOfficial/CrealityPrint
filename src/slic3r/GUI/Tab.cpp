// #include "libslic3r/GCodeSender.hpp"
#include "Widgets/ControlAppearance.hpp"
#include "imgui/checkbox_style.h"
//#include "slic3r/Utils/Serial.hpp"
#include "Tab.hpp"
#include "SingleChoiceDialog.hpp"
#include "NotificationManager.hpp"
#include "GUI.hpp"
#include "ParameterSwitchTrace.hpp"
#include "DoubleWallColorChange.hpp"
#include "DoubleWallSurfaceWarning.hpp"
#include "PresetHints.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/NozzlePreset.hpp"
#include "libslic3r/FDM/MachineVender.hpp"
#include "libslic3r/MaterialListManager.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelObject.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "WipeTowerDialog.hpp"

#include "Search.hpp"
#include "OG_CustomCtrl.hpp"
#include "slic3r/GUI/simple/MCPChatPanel.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <boost/any.hpp>
#include <string>
#include <wx/app.h>
#include <wx/button.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>

#include <wx/bmpcbox.h>
#include <wx/bmpbuttn.h>
#include <wx/string.h>
#include <wx/treectrl.h>
#include <wx/imaglist.h>
#include <wx/settings.h>
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/filedlg.h>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include "libslic3r/libslic3r.h"
#include "wxExtensions.hpp"
#include "PresetComboBoxes.hpp"
#include <wx/weakref.h>
#include <wx/wupdlock.h>

#include "GUI_App.hpp"
#include "SupportFilamentWarnings.hpp"
#include "GUI_ObjectList.hpp"
#include "Plater.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "UnsavedChangesDialog.hpp"
#include "SavePresetDialog.hpp"
#include "EditGCodeDialog.hpp"
#include "MsgDialog.hpp"
#include "Notebook.hpp"
#include "CrealityBedModelMapping.hpp"

#include "Widgets/Button.hpp"
#include "Widgets/InputMetrics.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/TabCtrl.hpp"
#include "Widgets/SwitchButton.hpp"
#include "Widgets/HoverBorderIcon.hpp"
#include "MarkdownTip.hpp"
#include "Search.hpp"
#include "BedShapeDialog.hpp"
#include "libslic3r/GCode/Thumbnails.hpp"

#include <boost/log/trivial.hpp>
#include <wx/dataview.h>

#include "BedShapeDialog.hpp"
// #include "BonjourDialog.hpp"
#include "AccelerationAndSpeedLimitDialog.hpp"
#ifdef WIN32
	#include <commctrl.h>
#endif // WIN32

#include "../Config/OptionConfig.h"

#include "slic3r/GUI/ParamsDialog.hpp"
#include "CommunicateWithCXCloud.hpp"
#include "libslic3r/ModelVolume.hpp"

#include "../Utils/TestHelper.hpp"

namespace Slic3r {
namespace GUI {


static void rescale_support_recommendation_button(Button* button)
{
    const int height = button->FromDIP(24);
    button->SetFont(Label::Body_14);
    // Allow the link to shrink in the sidebar and ellipsize long translations.
    button->wxWindow::SetMinSize(wxSize(0, height));
    button->SetMaxSize(wxSize(-1, height));
}

static void paint_support_recommendation_button(Button* button)
{
    wxAutoBufferedPaintDC dc(button);
    const bool on_process_surface = paint_settings_panel_background(dc, *button);
    if (!on_process_surface) {
        dc.SetBackground(wxBrush(button->GetParent()->GetBackgroundColour()));
        dc.Clear();
    }
    const wxSize size = button->GetClientSize();
    int visible_right = size.x;
    for (wxWindow* ancestor = button->GetParent(); ancestor; ancestor = ancestor->GetParent()) {
        const wxPoint right = ancestor->ClientToScreen(wxPoint(ancestor->GetClientSize().x, 0));
        visible_right = std::min(visible_right, button->ScreenToClient(right).x);
    }

    const bool dark = wxGetApp().dark_mode();
    const bool enabled = button->IsEnabled();
    const bool hovered = enabled && button->GetClientRect().Contains(button->ScreenToClient(wxGetMousePosition()));
    const bool pressed = hovered && button->HasCapture();
    wxColour ink(dark ? "#FFFFFF" : "#000000");
    if (!enabled) {
        ink = wxColour(dark ? "#7C8794" : "#9199A6");
    } else if (hovered) {
        const double opacity = dark ? 0.14 : (pressed ? 0.06 : 0.20);
        const int overlay = pressed ? 0 : 255;
        const auto composite = [overlay, opacity](int channel) {
            return static_cast<unsigned char>(std::lround(channel + (overlay - channel) * opacity));
        };
        ink = wxColour(composite(31), composite(202), composite(99));
    }

    wxBitmap icon = create_scaled_bitmap("support_recommendation", button, 16);
    if (icon.IsOk()) {
        wxImage mask = icon.ConvertToImage();
        if (mask.HasAlpha()) {
            mask.SetRGB(wxRect(wxPoint(0, 0), mask.GetSize()), ink.Red(), ink.Green(), ink.Blue());
            icon = wxBitmap(mask, -1, icon.GetScaleFactor());
        }
    }
    const wxSize icon_size = icon.IsOk() ? icon.GetLogicalSize() : wxSize(0, 0);
    const int gap = icon.IsOk() ? button->FromDIP(4) : 0;
    const int right = visible_right - button->FromDIP(6);
    const int available = right - icon_size.x - gap;
    if (available <= 0 || size.y <= 0)
        return;

    wxFont font = button->GetFont();
    font.SetUnderlined(true);
    dc.SetFont(font);
    dc.SetTextForeground(ink);
    const wxString text = wxControl::Ellipsize(button->GetLabel(), dc, wxELLIPSIZE_END, available);
    const wxSize text_size = dc.GetTextExtent(text);
    const int text_x = right - text_size.x;
    const int link_x = text_x - gap - icon_size.x;
    if (on_process_surface) {
        const int divider_height = button->FromDIP(1);
        const int divider_width = std::max(0, link_x - button->FromDIP(8));
        paint_parameter_section_divider(dc, wxRect(0, (size.y - divider_height) / 2, divider_width, divider_height));
    }
    if (icon.IsOk())
        dc.DrawBitmap(icon, link_x, (size.y - icon_size.y) / 2, true);
    dc.DrawText(text, text_x, (size.y - text_size.y) / 2);
}

#define DISABLE_UNDO_SYS

static const std::vector<std::string> plate_keys = { "curr_bed_type", "first_layer_print_sequence", "first_layer_sequence_choice", "other_layers_print_sequence", "other_layers_sequence_choice", "print_sequence", "spiral_mode"};

static bool is_zaa_ui_mutex_key(const std::string& opt_key)
{
    return opt_key == "zaa_enabled" || opt_key == "enable_mixed_color_sublayer" ||
           opt_key == "seam_slope_type" || opt_key == "spiral_mode" || opt_key == "enable_arc_fitting";
}

static bool zaa_ui_changed_feature_enabled(const std::string& opt_key,
                                           const DynamicPrintConfig& config, bool& enabled)
{
    if (opt_key == "zaa_enabled" || opt_key == "enable_mixed_color_sublayer" ||
        opt_key == "spiral_mode" || opt_key == "enable_arc_fitting") {
        enabled = config.opt_bool(opt_key);
        return true;
    }
    if (opt_key == "seam_slope_type") {
        enabled = config.opt_enum<SeamScarfType>(opt_key) != SeamScarfType::None;
        return true;
    }
    return false;
}

static ZaaUiReentryAction zaa_ui_reentry_action(const std::string& opt_key,
                                                 const DynamicPrintConfig& config,
                                                 ZaaUiChangeScope scope)
{
    if (!is_zaa_ui_mutex_key(opt_key))
        return ZaaUiReentryAction::ProcessNormally;

    bool enabled = false;
    if (!zaa_ui_changed_feature_enabled(opt_key, config, enabled))
        return ZaaUiReentryAction::ProcessNormally;

    Plater* plater = wxGetApp().plater();
    return plater == nullptr ? ZaaUiReentryAction::ProcessNormally :
        plater->get_zaa_ui_reentry_action(opt_key, scope, enabled);
}

static ModelObject* zaa_owner_model_object(ObjectBase* object)
{
    if (ModelObject* model_object = dynamic_cast<ModelObject*>(object))
        return model_object;
    if (ModelVolume* volume = dynamic_cast<ModelVolume*>(object))
        return volume->get_object();
    return nullptr;
}

// Surface edits keep working after this advisory. Defer the modal until the
// option change has finished so it cannot re-enter a partially applied config.
static void warn_double_wall_surface_effect()
{
    static bool pending = false;
    if (pending)
        return;
    pending = true;
    wxTheApp->CallAfter([] {
        ScopeGuard reset([] { pending = false; });
        if (Plater* plater = wxGetApp().plater()) {
            MessageDialog dialog(plater,
                _L("Embossing or applying fuzzy skin to a double-wall mixed-color region may change wall thickness and the color blending effect. The printed color and surface appearance may be unpredictable. Please check the sliced preview and make a test print."),
                _L("Warning"), wxOK | wxICON_WARNING);
            dialog.ShowModal();
        }
    });
}

static bool fuzzy_skin_enabled(const ConfigBase& config)
{
    const ConfigOption* option = config.option("fuzzy_skin");
    return option != nullptr && option->getInt() != int(FuzzySkinType::None);
}

static void zaa_append_unique_object(ModelObjectPtrs& objects, ModelObject* object)
{
    if (object != nullptr && std::find(objects.begin(), objects.end(), object) == objects.end())
        objects.emplace_back(object);
}

struct FilamentVariantTabState
{
    std::vector<std::pair<int, wxString>> layout;
    std::map<int, wxString> unavailable_reasons;
    std::string configuration_error;
};

// Keep the new dialog-only state outside Tab/TabFilament. These GUI classes
// cross incremental-build boundaries, so changing their object size may leave
// stale allocation sites and corrupt the following TabPrintModel members.
static std::map<const TabFilament*, FilamentVariantTabState>& filament_variant_states()
{
    static std::map<const TabFilament*, FilamentVariantTabState> states;
    return states;
}

static FilamentVariantTabState& filament_variant_state(const TabFilament* tab)
{
    return filament_variant_states()[tab];
}

struct ProcessVariantGroup
{
    std::string key;
    NozzleVariantInfo variant;
    std::vector<int> physical_extruder_ids;
    std::vector<int> config_indices;
    ExtruderType drive {etDirectDrive};
    bool show_drive {false};
};

static std::vector<size_t> process_variant_group_source_indices(
    const DynamicPrintConfig& config, const ProcessVariantGroup& group, size_t option_size);

struct ProcessVariantTabState
{
    std::vector<ProcessVariantGroup> groups;
    std::string configuration_error;
};

static std::map<const Tab*, ProcessVariantTabState>& process_variant_states()
{
    static std::map<const Tab*, ProcessVariantTabState> states;
    return states;
}

static ProcessVariantTabState& process_variant_state(const Tab* tab)
{
    return process_variant_states()[tab];
}

struct SharedNozzleTransferState
{
    DynamicPrintConfig source;
    DynamicPrintConfig printer;
    std::vector<std::string> options;
};

static std::map<const Tab*, SharedNozzleTransferState>& shared_nozzle_transfer_states()
{
    static std::map<const Tab*, SharedNozzleTransferState> states;
    return states;
}

static bool is_filament_variant_option(const std::string& option_key)
{
    return filament_options_with_variant.count(option_key) != 0 &&
           !is_filament_variant_selector(option_key);
}

static bool is_process_variant_option(const std::string& option_key)
{
    return print_options_with_variant.count(option_key) != 0 &&
           !is_process_variant_selector(option_key);
}

static std::pair<std::string, int> split_process_variant_option_id(const std::string& option_id)
{
    const size_t separator = option_id.rfind('#');
    if (separator == std::string::npos || separator + 1 >= option_id.size())
        return {option_id, -1};
    try {
        return {option_id.substr(0, separator), std::stoi(option_id.substr(separator + 1))};
    } catch (const std::exception&) {
        return {option_id, -1};
    }
}

static void set_process_variant_field_value(Page* page, const std::string& option_id, const boost::any& value)
{
    if (page == nullptr)
        return;
    const auto [base_key, source_index] = split_process_variant_option_id(option_id);
    Field* field = page->get_field(base_key);
    if (source_index >= 0) {
        if (auto* multi_variant = dynamic_cast<MultiVariantField*>(field)) {
            multi_variant->set_index_value(source_index, value);
            return;
        }
        field = page->get_field(base_key, source_index);
    }
    if (field != nullptr)
        field->set_value(value, false);
}

struct PrinterNozzleVariantUiEntry
{
    ComboBox*                      combo {nullptr};
    std::vector<NozzleVariantInfo> variants;
};

struct ExtruderPageSelection
{
    wxWeakRef<ComboBox> choice;
    std::vector<int> indices;
    int selected {-1};

    void refresh(const std::vector<std::pair<int, wxString>>& items)
    {
        indices.clear();
        if (choice)
            choice->Clear();
        for (const auto& item : items) {
            indices.push_back(item.first);
            if (choice)
                choice->Append(item.second);
        }
        auto it = std::find(indices.begin(), indices.end(), selected);
        if (it == indices.end()) {
            it = indices.begin();
            selected = indices.empty() ? -1 : indices.front();
        }
        if (choice) {
            if (!indices.empty())
                choice->SetSelection(int(it - indices.begin()));
            choice->Enable(indices.size() > 1);
        }
    }
};

struct PrinterNozzleVariantUiState
{
    bool                                     updating {false};
    // These two flags describe the persistent Page definitions. Page::clear()
    // only destroys active controls, so it must not reset this mode.
    bool                                     page_mode_initialized {false};
    bool                                     pages_use_variant_selector {false};
    bool                                     shared_page {false};
    ExtruderPageSelection                    parameter_type;
    size_t                                   diameter_field_count {0};
    wxWeakRef<wxStaticText>                  diameter_label;
    wxWeakRef<::TextInput>                   diameter_value;
    bool                                     motion_fields_per_nozzle {false};
    std::vector<PrinterNozzleVariantUiEntry> extruders;
    // Visible Motion ability rows and their physical nozzle positions.
    std::vector<ProcessVariantGroup>         motion_groups;
    std::string configuration_error;
};

static std::map<const TabPrinter*, PrinterNozzleVariantUiState>& printer_nozzle_variant_ui_states()
{
    static std::map<const TabPrinter*, PrinterNozzleVariantUiState> states;
    return states;
}

static PrinterNozzleVariantUiState& printer_nozzle_variant_ui_state(const TabPrinter* tab)
{
    return printer_nozzle_variant_ui_states()[tab];
}

static bool printer_uses_shared_extruder_page(const DynamicPrintConfig& config)
{
    return nozzle_preset_capabilities(config).supports_multi_diameter();
}

// Choose a parameter type without changing the installed hardware.
static void append_extruder_type_selector(TabPrinter* tab, const ConfigOptionsGroupShp& group)
{
    const wxString title = _L("Type");
    Line line{title, wxEmptyString};
    line.full_width = 1;
    line.widget = [tab, title, width = int(group->label_width)](wxWindow* parent) {
        auto* fields = new wxBoxSizer(wxVERTICAL);
        const int em = wxGetApp().em_unit();
        auto add_label = [&](wxBoxSizer* target, const wxString& text) {
            auto* label = new wxStaticText(parent, wxID_ANY, text, wxDefaultPosition, wxSize(width * em, -1));
            label->SetFont(wxGetApp().normal_font());
            wxGetApp().UpdateDarkUI(label);
            bind_settings_label_background(*label);
            target->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, em);
            return label;
        };
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        add_label(row, title);
        auto* combo = new ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                   wxSize(18 * em, -1), 0, nullptr, wxCB_READONLY);
        combo->SetFont(Label::Body_14);
        combo->GetDropDown().SetUseContentWidth(true);
        combo->EnableAutoPopupDirection();
        row->Add(combo, 0, wxALIGN_CENTER_VERTICAL);
        auto& state = printer_nozzle_variant_ui_state(tab);
        state.parameter_type.choice = combo;
        fields->Add(row);

        auto* diameter_row = new wxBoxSizer(wxHORIZONTAL);
        state.diameter_label = add_label(diameter_row, _L("Nozzle diameter"));
        auto* diameter = new ::TextInput(parent, wxEmptyString, _L("mm"), wxEmptyString, wxDefaultPosition,
                                         wxSize(Field::def_width_wider() * em, wxDefaultCoord));
        diameter->GetTextCtrl()->SetFont(Label::Body_14);
        wxGetApp().UpdateDarkUI(diameter);
        diameter->Disable();
        diameter->GetTextCtrl()->SetEditable(false);
        state.diameter_value = diameter;
        diameter_row->Add(diameter, 0, wxALIGN_CENTER_VERTICAL);
        fields->Add(diameter_row, 0, wxTOP, em / 2);
        combo->Bind(wxEVT_COMBOBOX, [tab, combo](wxCommandEvent& event) {
            event.StopPropagation();
            auto& current = printer_nozzle_variant_ui_state(tab);
            auto& selection = current.parameter_type;
            const int index = combo->GetSelection();
            if (current.updating || selection.choice.get() != combo || index < 0 || size_t(index) >= selection.indices.size())
                return;
            selection.selected = selection.indices[index];
            tab->refresh_nozzle_variant_ui(true);
        });
        return fields;
    };
    group->append_line(line);
}

static bool printer_uses_nozzle_variant_selector(const DynamicPrintConfig& config)
{
    if (has_nozzle_type_parameters(config))
        return true; // Shared identity does not depend on optional display names.
    const auto* ids = config.option<ConfigOptionStrings>("nozzle_variant_ids");
    const auto* diameters = config.option<ConfigOptionFloats>("nozzle_variant_diameters");
    const auto* extruder_ids = config.option<ConfigOptionInts>("nozzle_variant_extruder_ids");
    return ids != nullptr && diameters != nullptr && extruder_ids != nullptr && !ids->empty() &&
           ids->size() == diameters->size() && ids->size() == extruder_ids->size();
}

static bool printer_uses_motion_variant_fields(const DynamicPrintConfig& config)
{
    if (has_nozzle_type_parameters(config))
        return printer_uses_nozzle_variant_selector(config);
    return printer_uses_nozzle_variant_selector(config) &&
           config.printer_motion_options_per_nozzle() &&
           config.printer_motion_option_stride() == 1;
}

static ExtruderType printer_physical_extruder_type(const DynamicPrintConfig& config, int physical_extruder)
{
    const auto* types = dynamic_cast<const ConfigOptionVector<int>*>(config.option("extruder_type"));
    if (types == nullptr || types->empty())
        return etDirectDrive;
    const int value = types->get_at(size_t(std::max(0, physical_extruder)));
    return value >= int(etDirectDrive) && value <= int(etMaxExtruderType)
        ? ExtruderType(value) : etDirectDrive;
}

static int filament_printer_variant_row(const DynamicPrintConfig& config, int physical_extruder,
                                        ExtruderType extruder_type, NozzleVolumeType volume_type,
                                        int nozzle_variant_index);
static std::string nozzle_variant_parameter_key(const NozzleVariantInfo& variant);

static wxString single_nozzle_ui_diameter(const PresetBundle& bundle)
{
    if (multi_nozzle_diameter_mode_enabled(bundle.project_config))
        return {};
    const auto* variant = bundle.printers.get_edited_preset().config.option<ConfigOptionString>("printer_variant");
    return variant ? from_u8(variant->value) : wxString();
}

static bool can_edit_single_nozzle_diameters(const PresetBundle& bundle)
{
    return (wxGetApp().isAlpha() || wxGetApp().app_config->get("is_factory_mode") == "true") &&
           !single_nozzle_ui_diameter(bundle).empty();
}

static std::vector<ProcessVariantGroup> nozzle_type_ui_groups(
    const DynamicPrintConfig& config, NozzleParameterTable table,
    const PresetBundle& bundle, const std::vector<int>& config_indices)
{
    const char* key = nozzle_type_parameter_key(table);
    const auto* types = config.option<ConfigOptionStrings>(key);
    if (types == nullptr || types->empty())
        throw ConfigurationError("Missing editable nozzle type identities");

    // Each table maps installed positions to its own source rows. Multiple diameters can share a row.
    const auto* installed = bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    const wxString diameter = single_nozzle_ui_diameter(bundle);
    double target = 0.;
    const bool filter = !diameter.empty() && diameter.ToCDouble(&target);
    std::map<int, std::vector<int>> slots;
    for (size_t i = 0; i < config_indices.size(); ++i) {
        if (filter && (!installed || i >= installed->size() || std::abs(installed->values[i] - target) >= EPSILON))
            continue;
        const int row = config_indices[i];
        if (row < 0 || size_t(row) >= types->size())
            throw ConfigurationError(std::string(key) + ": missing parameter type for the selected nozzle");
        slots[row].push_back(int(i));
    }

    std::vector<ProcessVariantGroup> groups;
    for (size_t row = 0; row < types->size(); ++row) {
        // Keep all types available when no installed nozzle matches the single-diameter preset.
        const auto selected = slots.find(int(row));
        if (!slots.empty() && selected == slots.end())
            continue;
        bool found = false;
        for (int drive = int(etDirectDrive); drive <= int(etMaxExtruderType); ++drive)
            for (int flow = int(nvtStandard); flow <= int(nvtMaxNozzleVolumeType); ++flow)
                if (types->values[row] == nozzle_parameter_variant_name(ExtruderType(drive), NozzleVolumeType(flow))) {
                    ProcessVariantGroup group;
                    group.key = types->values[row];
                    group.variant.nozzle_diameter = 0.; // Type labels have no diameter component.
                    group.variant.nozzle_volume_type = NozzleVolumeType(flow);
                    group.drive = ExtruderType(drive);
                    group.show_drive = true;
                    if (selected != slots.end())
                        group.physical_extruder_ids = std::move(selected->second);
                    group.config_indices.push_back(int(row));
                    groups.push_back(std::move(group));
                    found = true;
                }
        if (!found)
            throw ConfigurationError("Unknown editable nozzle type: " + types->values[row]);
    }
    return groups;
}

static std::vector<ProcessVariantGroup> current_printer_motion_variant_groups(
    const DynamicPrintConfig& config, const PresetBundle& bundle, const std::vector<int>& config_indices);
static std::vector<size_t> printer_motion_variant_group_source_indices(
    const DynamicPrintConfig& config, const ProcessVariantGroup& group, size_t option_size);

static int printer_nozzle_variant_config_index(const DynamicPrintConfig& config,
                                               const PresetBundle& bundle,
                                               int physical_extruder)
{
    if (!printer_uses_nozzle_variant_selector(config))
        return physical_extruder;

    const NozzleVariantInfo selected = bundle.get_selected_nozzle_variant(size_t(physical_extruder));
    const ExtruderType extruder_type = printer_physical_extruder_type(config, physical_extruder);
    if (has_nozzle_type_parameters(config)) {
        const int row = find_nozzle_type_parameter_row(config, NozzleParameterTable::Printer,
            printer_physical_extruder_type(config, physical_extruder), selected.nozzle_volume_type);
        if (row < 0)
            throw ConfigurationError("Missing printer parameter type for the selected nozzle");
        return row;
    }
    NozzleVolumeType volume_type = selected.nozzle_volume_type == nvtHybrid
        ? nvtStandard : selected.nozzle_volume_type;
    int config_index = filament_printer_variant_row(
        config, physical_extruder, extruder_type, volume_type, selected.variant_index);
    if (config_index < 0 && volume_type != nvtStandard) {
        volume_type = nvtStandard;
        config_index = filament_printer_variant_row(
            config, physical_extruder, extruder_type, volume_type, selected.variant_index);
    }

    // Legacy multi-extruder profiles do not have diameter-specific parameter
    // rows. Keep their physical-extruder mapping instead of borrowing a row
    // from another nozzle or extruder.
    if (config_index < 0) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": variant row not found, extruder="
                                   << physical_extruder + 1 << ", variant_index="
                                   << selected.variant_index;
        return physical_extruder;
    }
    return config_index;
}

static wxString printer_nozzle_volume_label(NozzleVolumeType volume_type)
{
    switch (volume_type) {
    case nvtHighFlow:    return _L("High Flow");
    case nvtHybrid:      return _L("Hybrid");
    case nvtTPUHighFlow: return _L("TPU High Flow");
    case nvtStandard:
    default:             return _L("Standard");
    }
}

static wxString printer_nozzle_variant_label(const NozzleVariantInfo& variant)
{
    wxString diameter = wxString::Format("%.2f", variant.nozzle_diameter);
    while (diameter.EndsWith("0"))
        diameter.RemoveLast();
    if (diameter.EndsWith("."))
        diameter.RemoveLast();
    return wxString::Format("%s-%s", diameter, printer_nozzle_volume_label(variant.nozzle_volume_type));
}

static wxString nozzle_drive_label(ExtruderType drive)
{
    if (drive == etDirectDrive4IN1)
        return _L("Direct Drive") + " 4IN1";
    return drive == etBowden ? _L("Bowden") : _L("Direct Drive");
}

static wxString shared_nozzle_group_label(const ProcessVariantGroup& group, bool compact = false)
{
    if (group.variant.nozzle_diameter <= 0.)
        return wxString::Format(compact ? "%s/%s" : "%s / %s", nozzle_drive_label(group.drive),
            printer_nozzle_volume_label(group.variant.nozzle_volume_type));
    const wxString label = printer_nozzle_variant_label(group.variant);
    return group.show_drive ? wxString::Format("%s / %s",
        nozzle_drive_label(group.drive), label) : label;
}

static int printer_page_extruder_id(const PageShp& page, size_t extruder_count)
{
    if (page == nullptr)
        return -1;
    wxString number;
    long value = 0;
    if (!page->title().StartsWith("Extruder ", &number) || !number.ToLong(&value) ||
        value <= 0 || size_t(value) > extruder_count)
        return -1;
    return int(value - 1);
}

static bool printer_option_uses_nozzle_variant_row(const std::string& key)
{
    return key == "min_layer_height" || key == "max_layer_height" ||
           printer_options_with_variant_1.count(key) != 0;
}

static NozzleVolumeType filament_nozzle_volume_type(NozzleVolumeType type);

static int filament_printer_variant_row(const DynamicPrintConfig& config, int physical_extruder,
                                        ExtruderType extruder_type, NozzleVolumeType volume_type,
                                        int nozzle_variant_index)
{
    const auto* extruder_ids = config.option<ConfigOptionInts>("printer_extruder_id");
    const auto* extruder_variants = config.option<ConfigOptionStrings>("printer_extruder_variant");
    const auto* nozzle_variants = config.option<ConfigOptionInts>("printer_nozzle_variant");
    if (extruder_variants == nullptr || extruder_variants->empty())
        return -1;

    const std::string wanted = get_extruder_variant_string(extruder_type, volume_type);
    for (size_t index = 0; index < extruder_variants->size(); ++index) {
        if (extruder_variants->values[index] != wanted)
            continue;
        if (extruder_ids != nullptr && !extruder_ids->empty() &&
            extruder_ids->get_at(index) != physical_extruder + 1)
            continue;
        if (nozzle_variants != nullptr && !nozzle_variants->empty() &&
            nozzle_variants->get_at(index) != nozzle_variant_index)
            continue;
        return int(index);
    }
    return -1;
}

static const char* preset_search_icon_name()
{
    return wxGetApp().dark_mode() ? "search" : "search_light";
}

static wxColour preset_top_panel_colour()
{
    return wxGetApp().dark_mode() ? wxColour("#4B4B4D") : wxColour("#FFFFFF");
}

void Tab::Highlighter::set_timer_owner(wxEvtHandler* owner, int timerid/* = wxID_ANY*/)
{
    m_timer.SetOwner(owner, timerid);
}

void Tab::Highlighter::init(std::pair<OG_CustomCtrl*, bool*> params)
{
    init(params.first, params.second, false);
}

void Tab::Highlighter::init(wxWindow* window, bool* show_blink_ptr, bool highlight_foreground)
{
    if (m_timer.IsRunning())
        invalidate();
    if (!window || !show_blink_ptr)
        return;

    m_timer.Start(300, false);

    m_custom_ctrl = window;
    m_show_blink_ptr = show_blink_ptr;
    m_highlight_foreground = highlight_foreground;
    if (m_highlight_foreground) {
        m_original_colour = m_custom_ctrl->GetForegroundColour();
        m_custom_ctrl->SetForegroundColour("#15BF59");
    }

    *m_show_blink_ptr = true;
    m_custom_ctrl->Refresh();
}

void Tab::Highlighter::invalidate()
{
    m_timer.Stop();

    if (m_custom_ctrl && m_show_blink_ptr) {
        *m_show_blink_ptr = false;
        if (m_highlight_foreground)
            m_custom_ctrl->SetForegroundColour(m_original_colour);
        m_custom_ctrl->Refresh();
        m_show_blink_ptr = nullptr;
        m_custom_ctrl = nullptr;
    }

    m_blink_counter = 0;
    m_highlight_foreground = false;
}

void Tab::Highlighter::blink()
{
    if (m_custom_ctrl && m_show_blink_ptr) {
        *m_show_blink_ptr = !*m_show_blink_ptr;
        if (m_highlight_foreground)
            m_custom_ctrl->SetForegroundColour(*m_show_blink_ptr ? wxColour("#15BF59") : m_original_colour);
        m_custom_ctrl->Refresh();
    }
    else
        return;

    if ((++m_blink_counter) == 11)
        invalidate();
}

//BBS: GUI refactor
Tab::Tab(ParamsPanel* parent, const wxString& title, Preset::Type type) :
    m_parent(parent), m_title(title), m_type(type)
{
    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL/*, name*/);
    this->SetFont(Slic3r::GUI::wxGetApp().normal_font());

    wxGetApp().UpdateDarkUI(this);
    if (m_type == Preset::TYPE_PRINT) {
        SetName("right_settings_preset_container");
        bind_settings_panel_background(*this);
    }
    SetBackgroundColour(settings_panel_background(this, *wxWHITE));

    m_compatible_printers.type			= Preset::TYPE_PRINTER;
    m_compatible_printers.key_list		= "compatible_printers";
    m_compatible_printers.key_condition	= "compatible_printers_condition";
    //m_compatible_printers.dialog_title  = _L("Compatible printers");
    //m_compatible_printers.dialog_label  = _L("Select the printers this profile is compatible with.");

    m_compatible_prints.type			= Preset::TYPE_PRINT;
    m_compatible_prints.key_list 		= "compatible_prints";
    m_compatible_prints.key_condition	= "compatible_prints_condition";
    //m_compatible_prints.dialog_title 	= _L("Compatible print profiles");
    //m_compatible_prints.dialog_label 	= _L("Select the print profiles this profile is compatible with.");

     wxGetApp().tabs_list.push_back(this);

    m_em_unit = em_unit(m_parent); //wxGetApp().em_unit();

    m_config_manipulation = get_config_manipulation();

    Bind(wxEVT_SIZE, ([](wxSizeEvent &evt) {
        //for (auto page : m_pages)
        //    if (! page.get()->IsShown())
        //        page->layout_valid = false;
        evt.Skip();
    }));

    m_highlighter.set_timer_owner(this, 0);
    this->Bind(wxEVT_TIMER, [this](wxTimerEvent&)
    {
        m_highlighter.blink();
    });
}

void Tab::set_type()
{
    if (m_name == PRESET_PRINT_NAME)              { m_type = Slic3r::Preset::TYPE_PRINT; }
    else if (m_name == "sla_print")     { m_type = Slic3r::Preset::TYPE_SLA_PRINT; }
    else if (m_name == PRESET_FILAMENT_NAME)      { m_type = Slic3r::Preset::TYPE_FILAMENT; }
    else if (m_name == "sla_material")  { m_type = Slic3r::Preset::TYPE_SLA_MATERIAL; }
    else if (m_name == PRESET_PRINTER_NAME)       { m_type = Slic3r::Preset::TYPE_PRINTER; }
    else                                { m_type = Slic3r::Preset::TYPE_INVALID; assert(false); }
}

static bool is_sidebar_process_preset(const wxWindow& tab, Preset::Type type)
{
    return type == Preset::TYPE_PRINT && tab.GetParent()->GetName() == "right_settings_process_panel";
}

// Retire hidden process controls when the printer, DPI or theme changes.
static void discard_inactive_process_pages(const Tab& tab, const std::vector<PageShp>& pages, Page* active)
{
    if (!is_sidebar_process_preset(tab, tab.type()))
        return;
    for (const auto& page : pages) {
        if (page.get() == active)
            continue;
        for (const auto& group : page->m_optgroups) {
            if (wxSizer* sizer = group->sizer) {
                group->clear();
                sizer->Clear(true);
                page->vsizer()->Remove(sizer);
            }
        }
    }
}

// sub new
//BBS: GUI refactor, change tab to fit into ParamsPanel
void Tab::create_preset_tab()
{
#ifdef __WXGTK__
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetDoubleBuffered(true);
    Bind(wxEVT_ERASE_BACKGROUND, [](wxEraseEvent&) {});
#endif
//move to ParamsPanel
/*#ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif //__WINDOWS__*/
    auto panel = this;

    m_preset_bundle = wxGetApp().preset_bundle;

    // Vertical sizer to hold the choice menu and the rest of the page.
/*#ifdef __WXOSX__
    auto  *main_sizer = new wxBoxSizer(wxVERTICAL);
    main_sizer->SetSizeHints(this);
    this->SetSizer(main_sizer);

    // Create additional panel to Fit() it from OnActivate()
    // It's needed for tooltip showing on OSX
    m_tmp_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
    auto panel = m_tmp_panel;
    auto  sizer = new wxBoxSizer(wxVERTICAL);
    m_tmp_panel->SetSizer(sizer);
    m_tmp_panel->Layout();

    main_sizer->Add(m_tmp_panel, 1, wxEXPAND | wxALL, 0);
#else
    Tab *panel = this;
    auto  *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->SetSizeHints(panel);
    panel->SetSizer(sizer);
#endif //__WXOSX__*/

    // BBS: model config
    if (m_type < Preset::TYPE_COUNT) {
        // preset chooser
        m_presets_choice = new TabPresetComboBox(panel, m_type);
        // m_presets_choice->SetFont(Label::Body_10); // BBS
        m_presets_choice->SetSize(0, 0);
        m_presets_choice->SetFont(Label::Body_14);
        m_presets_choice->set_selection_changed_function([this](int selection) {
            if (!m_presets_choice->selection_is_changed_according_to_physical_printers())
            {
                if (m_type == Preset::TYPE_PRINTER && !m_presets_choice->is_selected_physical_printer())
                    m_preset_bundle->physical_printers.unselect_printer();

                // select preset
                std::string preset_name = Preset::remove_suffix_modified(m_presets_choice->GetString(selection).ToUTF8().data());
                if (m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_PRINT ||
                    (m_type == Preset::TYPE_PRINTER && !m_presets_choice->is_selected_physical_printer())) {
                    preset_name = m_presets_choice->preset_name_for_item(selection);
                    if (preset_name.empty() || !m_presets_choice->presets()->find_preset(preset_name, false)) {
                        BOOST_LOG_TRIVIAL(warning) << "Preset selection: missing preset for item=" << selection;
                        return;
                    }
                }
                select_preset(preset_name);
                //update_btns_enabling();
            }
        });
    }

    //printType
    auto color = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);

    //buttons
    m_scaled_buttons.reserve(6);
    m_scaled_bitmaps.reserve(4);

    m_top_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    if (m_type == Preset::TYPE_PRINT) {
        m_top_panel->SetName("right_settings_preset_header");
        bind_settings_panel_background(*m_top_panel);
    }
    // BBS: open this tab by select first
    m_top_panel->SetBackgroundColour(settings_panel_background(m_top_panel, preset_top_panel_colour()));
    m_top_panel->Bind(wxEVT_LEFT_UP, [this](auto & e) {
        restore_last_select_item();
    });

    bool is_dark = wxGetApp().dark_mode();
    //add_scaled_button(panel, &m_btn_compare_preset, "compare");
    add_border_hover_icon(m_top_panel, &m_btn_save_preset, is_dark ? "save_dark_default" : "save_light_default", wxSize(FromDIP(24), FromDIP(24)));
    add_border_hover_icon(m_top_panel, &m_btn_delete_preset, is_dark ? "cross" : "cross_light", wxSize(FromDIP(24), FromDIP(24)));
    //if (m_type == Preset::Type::TYPE_PRINTER)
    //    add_scaled_button(panel, &m_btn_edit_ph_printer, "cog");

    m_show_incompatible_presets = false;
    add_scaled_bitmap(this, m_bmp_show_incompatible_presets, "flag_red");
    add_scaled_bitmap(this, m_bmp_hide_incompatible_presets, "flag_green");

    //add_scaled_button(panel, &m_btn_hide_incompatible_presets, m_bmp_hide_incompatible_presets.name());

    //m_btn_compare_preset->SetToolTip(_L("Compare presets"));
    // TRN "Save current Settings"
    m_btn_save_preset->SetToolTip(wxString::Format(_L("Save current %s"), m_title));
    m_btn_delete_preset->SetToolTip(_(L("Delete this preset")));
    m_btn_delete_preset->Hide();

    /*add_scaled_button(panel, &m_question_btn, "question");
    m_question_btn->SetToolTip(_(L("Hover the cursor over buttons to find more information \n"
                                   "or click this button.")));

    add_scaled_button(panel, &m_search_btn, "search");
    m_search_btn->SetToolTip(format_wxstr(_L("Search in settings [%1%]"), "Ctrl+F"));*/

    // Bitmaps to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_lock  , "unlock_normal");
    add_scaled_bitmap(this, m_bmp_value_unlock, "lock_normal");
    m_bmp_non_system = &m_bmp_white_bullet;
    // Bitmaps to be shown on the "Undo user changes" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_revert, m_type == Preset::TYPE_PRINT ? "process_reset" : "undo");
    add_scaled_bitmap(this, m_bmp_white_bullet, "dot");
    // Bitmap to be shown on the "edit" button before to each editable input field.
    add_scaled_bitmap(this, m_bmp_edit_value, "edit");

    set_tooltips_text();

    create_preset_undo_button();
    add_scaled_button(m_top_panel, &m_undo_to_sys_btn, m_bmp_white_bullet.name());
    add_border_hover_icon(m_top_panel, &m_btn_search, preset_search_icon_name(), wxSize(FromDIP(24), FromDIP(24)));
    m_btn_search->SetToolTip(_L("Search in preset"));
    

    const bool sidebar_process_preset = is_sidebar_process_preset(*this, m_type);
    m_search_item = new StaticBox(m_top_panel);
    auto* search_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_search_input = new TextInput(m_search_item, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE);
    m_search_input->SetForegroundColour(wxColour(43, 52, 54));
    m_search_input->SetFont(wxGetApp().bold_font());

    if (sidebar_process_preset) {
        // Keep the popup anchor, but let the themed TextInput draw the entire frame.
        m_search_item->SetBorderWidth(0);
        search_sizer->Add(m_search_input, 1, wxEXPAND);
    } else {
        m_search_item->SetBackgroundColor(StateColor(std::pair<wxColour, int>(*wxWHITE, StateColor::Normal)));
        m_search_item->SetBorderColor(StateColor(std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Normal)));
        m_search_item->SetCornerRadius(5);
        m_search_input->SetBackgroundColour(wxColour(238, 238, 238));
        search_sizer->AddSpacer(2 * FromDIP(6));
        search_sizer->Add(m_search_input, 1, wxEXPAND | wxALL, FromDIP(2));
    }

    m_search_item->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
        m_search_input->SetFocus();
    });

    m_search_input->Bind(wxCUSTOMEVT_EXIT_SEARCH, [this](wxCommandEvent &) {
         Freeze();
        if (m_presets_choice) m_presets_choice->Show();
        m_btn_save_preset->Show();
        update_btns_enabling();
	    //m_btn_delete_preset->Show(); // ORCA: fixes delete preset button visible while search box focused
        m_undo_btn->Show(!is_sidebar_process_preset(*this, m_type) || m_undo_btn->IsThisEnabled());
        m_btn_search->Show();
        m_search_item->Hide();

        m_search_item->Refresh();
        m_search_item->Update();
        m_search_item->Layout();

        this->GetParent()->Refresh();
        this->GetParent()->Update();
        this->GetParent()->Layout();
        Thaw();
    });

    m_search_item->SetSizer(search_sizer);
    m_search_item->Layout();
    search_sizer->Fit(m_search_item);

    m_search_item->Hide();
    //m_btn_search->SetId(wxID_FIND_PROCESS);

    m_btn_search->Bind(
        wxEVT_LEFT_DOWN,
        [this](auto &e) {
         Freeze();
         if (m_presets_choice)
             m_presets_choice->Hide();

         m_btn_save_preset->Hide();
	     m_btn_delete_preset->Hide(); 
         m_undo_btn->Hide();          
         m_btn_search->Hide();
         m_search_item->Show();

         this->GetParent()->Refresh();
         this->GetParent()->Update();
         this->GetParent()->Layout();

         wxGetApp().plater()->search(false, m_type, m_top_panel->GetParent(), m_search_input, m_btn_search);
         Thaw();

        });

    m_undo_to_sys_btn->Bind(wxEVT_LEFT_DOWN, ([this](auto &e) { on_roll_back_value(true); }));
    /* m_search_btn->Bind(wxEVT_BUTTON, [](wxCommandEvent) { wxGetApp().plater()->search(false); });*/

    // Colors for ui "decoration"
    m_sys_label_clr			= wxGetApp().get_label_clr_sys();
    m_modified_label_clr	= wxGetApp().get_label_clr_modified();
    m_default_text_clr      = wxGetApp().get_label_clr_default();

    m_main_sizer = new wxBoxSizer( wxVERTICAL );
    m_top_sizer = new wxBoxSizer( wxHORIZONTAL );

    
    // BBS: model config
    if (m_presets_choice) {
        m_presets_choice->Reparent(m_top_panel);
        m_top_sizer->Add(m_presets_choice, 1, wxLEFT | wxALIGN_CENTER_VERTICAL, 10);
    } else {
        m_top_sizer->AddSpacer(10);
        m_top_sizer->AddStretchSpacer(1);
    }
    //

    m_top_sizer->Add(m_undo_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 5);
    const float scale_factor = /*wxGetApp().*/em_unit(this)*0.1;// GetContentScaleFactor();
#ifndef DISABLE_UNDO_SYS
    m_top_sizer->Add( m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_top_sizer->AddSpacer(8);
#else
    // Not laid out: hidden, or it stays at the panel's top-left corner, behind the preset combo.
    m_undo_to_sys_btn->Hide();
#endif
    m_top_sizer->Add( m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8  );
    m_top_sizer->Add( m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8 );
    m_top_sizer->Add( m_btn_search, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8 );
    m_top_sizer->Add( m_search_item, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT , 8 );

    if (dynamic_cast<TabPrint*>(this) == nullptr) {
        m_static_title = new Label(m_top_panel, Label::Body_12, _L("Advance"));
        m_static_title->Wrap( -1 );
        // BBS: open this tab by select first
        m_static_title->Bind(wxEVT_LEFT_UP, [this](auto& e) {
            restore_last_select_item();
        });
        m_top_sizer->Add( m_static_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8 );
        m_mode_view = new SwitchButton(m_top_panel, wxID_ABOUT);
        m_top_sizer->AddSpacer(4);
        m_top_sizer->Add( m_mode_view, 0, wxALIGN_CENTER_VERTICAL);
    }

    auto* right_padding = m_top_sizer->Add(10, 0);
    if (!sidebar_process_preset)
        m_top_sizer->SetMinSize(-1, 3 * m_em_unit);
    m_top_panel->SetSizer(m_top_sizer);
    if (m_presets_choice) {
        // The sidebar header (including its optional difference row) supplies the gap above the preset.
        const int flags = wxEXPAND | wxBOTTOM | (sidebar_process_preset ? 0 : wxTOP);
        auto* row = m_main_sizer->Add(m_top_panel, 0, flags, m_em_unit);
        if (sidebar_process_preset) {
#ifdef __WXMSW__
            // Re-enabling the frame after a modal dialog can erase the preset
            // well before WM_PAINT. Paint the complete field in one pass.
            m_presets_choice->SetBackgroundStyle(wxBG_STYLE_PAINT);
            m_presets_choice->SetDoubleBuffered(true);
#endif
            const auto rescale_spacing = [this, row, right_padding] {
                const int inset = FromDIP(8);
                row->SetBorder(inset);
                m_top_sizer->GetItem(m_presets_choice)->SetBorder(inset - FromDIP(settings_content_inset));
                m_presets_choice->setLeftMargin(inset);
                m_search_input->setLeftMargin(inset);
                m_top_sizer->GetItem(m_undo_btn)->SetBorder(inset);
                for (auto* action : {m_btn_save_preset, m_btn_delete_preset, m_btn_search})
                    m_top_sizer->GetItem(action)->SetBorder(inset);
                auto* search = m_top_sizer->GetItem(m_search_item);
                search->SetFlag(wxALIGN_CENTER_VERTICAL | wxLEFT);
                search->SetBorder(inset - FromDIP(settings_content_inset));
                right_padding->SetMinSize(
                    FromDIP(settings_card_margin) + inset - settings_process_scrollbar_right_inset(*this), 0);
            };
            rescale_spacing();
            m_top_panel->Bind(wxEVT_DPI_CHANGED, [this, rescale_spacing](wxDPIChangedEvent& event) {
                rescale_spacing();
                InvalidateBestSize();
                Layout();
                event.Skip();
            });
        }
    } else {
        m_top_panel->Hide();
    }

    //m_top_panel->Hide();

#if 0
#ifdef _MSW_DARK_MODE
    // Sizer with buttons for mode changing
    if (wxGetApp().tabs_as_menu())
#endif
        m_mode_sizer = new ModeSizer(panel, int (0.5*em_unit(this)));

    const float scale_factor = /*wxGetApp().*/em_unit(this)*0.1;// GetContentScaleFactor();
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 0, wxEXPAND | wxBOTTOM, 3);
    m_hsizer->Add(m_presets_choice, 0, wxLEFT | wxRIGHT | wxTOP | wxALIGN_CENTER_VERTICAL, 3);
    m_hsizer->AddSpacer(int(4*scale_factor));
    m_hsizer->Add(m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(4 * scale_factor));
    m_hsizer->Add(m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL);
    if (m_btn_edit_ph_printer) {
        m_hsizer->AddSpacer(int(4 * scale_factor));
        m_hsizer->Add(m_btn_edit_ph_printer, 0, wxALIGN_CENTER_VERTICAL);
    }
    m_hsizer->AddSpacer(int(/*16*/8 * scale_factor));
    m_hsizer->Add(m_btn_hide_incompatible_presets, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8 * scale_factor));
    m_hsizer->Add(m_question_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->Add(m_undo_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_search_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8*scale_factor));
    m_hsizer->Add(m_btn_compare_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(16*scale_factor));
    // m_hsizer->AddStretchSpacer(32);
    // StretchSpacer has a strange behavior under OSX, so
    // There is used just additional sizer for m_mode_sizer with right alignment
    if (m_mode_sizer) {
        auto mode_sizer = new wxBoxSizer(wxVERTICAL);
        // Don't set the 2nd parameter to 1, making the sizer rubbery scalable in Y axis may lead
        // to wrong vertical size assigned to wxBitmapComboBoxes, see GH issue #7176.
        mode_sizer->Add(m_mode_sizer, 0, wxALIGN_RIGHT);
        m_hsizer->Add(mode_sizer, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, wxOSX ? 15 : 10);
    }

    //Horizontal sizer to hold the tree and the selected page.
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 1, wxEXPAND, 0);

    //left vertical sizer
    m_left_sizer = new wxBoxSizer(wxVERTICAL);
    m_hsizer->Add(m_left_sizer, 0, wxEXPAND | wxLEFT | wxTOP | wxBOTTOM, 3);
#endif
    // tree
    m_tabctrl = new TabCtrl(panel->GetParent(), wxID_ANY, wxDefaultPosition, wxSize(20 * m_em_unit, -1),
        wxTR_NO_BUTTONS | wxTR_HIDE_ROOT | wxTR_SINGLE | wxTR_NO_LINES | wxWANTS_CHARS | wxTR_FULL_ROW_HIGHLIGHT);
    m_tabctrl->Bind(wxEVT_RIGHT_DOWN, [this](auto &e) {}); // disable right select
    m_tabctrl->SetFont(Label::Body_14);

    //m_left_sizer->Add(m_tabctrl, 1, wxEXPAND);
    const int img_sz = int(32 * scale_factor + 0.5f);
    m_icons = new wxImageList(img_sz, img_sz, false, 1);
    // Index of the last icon inserted into $self->{icons}.
    m_icon_count = -1;
    m_tabctrl->AssignImageList(m_icons);
    wxGetApp().UpdateDarkUI(m_tabctrl);

    // Delay processing of the following handler until the message queue is flushed.
    // This helps to process all the cursor key events on Windows in the tree control,
    // so that the cursor jumps to the last item.
    // BBS: bold selection
    m_tabctrl->Bind(wxEVT_TAB_SEL_CHANGING, [this](wxCommandEvent& event) {
        if (m_disable_tree_sel_changed_event)
            return;
        const auto sel_item = m_tabctrl->GetSelection();
        //OutputDebugStringA("wxEVT_TAB_SEL_CHANGING ");
        //OutputDebugStringA(m_title.c_str());
        //const auto selection = sel_item >= 0 ? m_tabctrl->GetItemText(sel_item) : "";
        //OutputDebugString(selection);
        //OutputDebugStringA("\n");
        m_tabctrl->SetItemBold(sel_item, false);
        });
    m_tabctrl->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& event) {
#ifdef __linux__
        // Events queue is opposite On Linux. wxEVT_SET_FOCUS invokes after wxEVT_TAB_SEL_CHANGED,
        // and a result wxEVT_KILL_FOCUS doesn't invoke for the TextCtrls.
        // So, call SetFocus explicitly for this control before changing of the selection.
        // Only when the focus is already in these settings: a page change that follows a selection in the
        // 3D scene must leave the keyboard there, or Delete and Ctrl+C/V go to this (often hidden) control.
        if (wxWindow* focus = wxWindow::FindFocus();
            focus != nullptr && (m_tabctrl->IsDescendant(focus) || (m_parent != nullptr && m_parent->IsDescendant(focus))))
            m_tabctrl->SetFocus();
#endif
            if (!m_disable_tree_sel_changed_event && !m_pages.empty()) {
                if (m_page_switch_running)
                    m_page_switch_planned = true;
                else {
                    m_page_switch_running = true;
                    do {
                        m_page_switch_planned = false;
                        m_tabctrl->Update();
                    } while (this->tree_sel_change_delayed(event));
                    m_page_switch_running = false;
                }
            }
        });

    m_tabctrl->Bind(wxEVT_KEY_DOWN, &Tab::OnKeyDown, this);

    // Process presets keep their category selector in this panel. Printer and
    // filament category selectors are reparented by ParamsPanel.
    if (m_type == Preset::TYPE_PRINT)
        m_main_sizer->Add(m_tabctrl, 0, wxEXPAND | wxALL, 0);

    if (m_type == Preset::TYPE_PRINT || m_type == Preset::TYPE_MODEL) {
        Bind(wxEVT_DESTROY, [this](wxWindowDestroyEvent& event) {
            process_variant_states().erase(this);
            shared_nozzle_transfer_states().erase(this);
            event.Skip();
        });

        m_process_variant_switch = new MultiSwitchBoard(panel, MultiSwitchBoard::Style::Underline);
        m_process_variant_switch->Bind(wxCUSTOMEVT_MULTISWITCH_SELECTION, [this](wxCommandEvent& event) {
            select_process_extruder(event.GetInt(), true);
        });

        m_process_variant_sizer = new wxBoxSizer(wxHORIZONTAL);
        m_process_variant_sizer->AddStretchSpacer(1);
        m_process_variant_sizer->Add(m_process_variant_switch, 0, wxALIGN_CENTER, 0);
        m_process_variant_sizer->AddStretchSpacer(1);
        m_main_sizer->Add(m_process_variant_sizer, 0, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(4));
        m_main_sizer->Show(m_process_variant_sizer, false);
    }

    this->SetSizer(m_main_sizer);
    //this->Layout();
    m_page_view = m_parent->get_paged_view();

    // Initialize the page.
/*#ifdef __WXOSX__
    auto page_parent = m_tmp_panel;
#else
    auto page_parent = this;
#endif

    m_page_view = new wxScrolledWindow(page_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_page_sizer = new wxBoxSizer(wxVERTICAL);
    m_page_view->SetSizer(m_page_sizer);
    m_page_view->SetScrollbars(1, 20, 1, 2);
    m_hsizer->Add(m_page_view, 1, wxEXPAND | wxLEFT, 5);*/

    //m_btn_compare_preset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) { compare_preset(); }));
    m_btn_save_preset->Bind(wxEVT_LEFT_DOWN, ([this](auto &e) { 
            /* const Preset&  sel_preset = m_presets->get_selected_preset();
            PresetCollection* collection = &GUI::wxGetApp().preset_bundle->prints;
            Preset*           p          = collection->find_preset(sel_preset.name, false);
            if (p) {
                if (p->is_default || p->is_system) {
                    save_preset();
                } else {
                    set_just_edit(true);
                    save_preset(std::string(), false, false, false, std::string(), true);
                    set_just_edit(false);
                }
            } else {*/
                save_preset();
            //}
    update_btns_enabling();
    update();
        }));
    if (m_type == Preset::TYPE_PRINT) {
        m_btn_save_preset->SetBorderWidth(0);
        m_btn_save_preset->UseToolbarButtonFeedback();
        m_btn_search->SetBorderWidth(0);
        m_btn_search->UseToolbarButtonFeedback();
    }
    m_btn_delete_preset->Bind(wxEVT_LEFT_DOWN, ([this](auto &e) { delete_preset(); }));
    /*m_btn_hide_incompatible_presets->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) {
        toggle_show_hide_incompatible();
    }));

    if (m_btn_edit_ph_printer)
        m_btn_edit_ph_printer->Bind(wxEVT_BUTTON, [this](wxCommandEvent e) {
            if (m_preset_bundle->physical_printers.has_selection())
                m_presets_choice->edit_physical_printer();
            else
                m_presets_choice->add_physical_printer();
        });*/

    // Initialize the DynamicPrintConfig by default keys/values.
    build();
    update_process_extruder_switch(false);

    // ys_FIXME: Following should not be needed, the function will be called later
    // (update_mode->update_visibility->rebuild_page_tree). This does not work, during the
    // second call of rebuild_page_tree m_tabctrl->GetFirstVisibleItem(); returns zero
    // for some unknown reason (and the page is not refreshed until user does a selection).
    if (m_type == Preset::TYPE_MODEL || m_type == Preset::TYPE_PLATE)
        defer_page_tree_rebuild();
    else
        rebuild_page_tree();

    m_completed = true;
    m_tabctrl->SetBackgroundColor(wxColor(0, 255, 0));
}

void Tab::create_preset_undo_button()
{
    const auto reset = [this](wxMouseEvent&) { on_roll_back_value(); };
    if (m_type == Preset::TYPE_PRINT) {
        HoverBorderIcon* button = nullptr;
        add_border_hover_icon(m_top_panel, &button, m_bmp_value_revert.name(), FromDIP(wxSize(24, 24)));
        button->SetIconScaleFactor(16.0 / 24.0);
        button->SetBorderWidth(0);
        button->Bind(wxEVT_LEFT_DOWN, reset);
        button->UseToolbarButtonFeedback();
        m_undo_btn = button;
    } else {
        ScalableButton* button = nullptr;
        add_scaled_button(m_top_panel, &button, m_bmp_white_bullet.name());
        button->Bind(wxEVT_LEFT_DOWN, reset);
        m_undo_btn = button;
    }
}

void Tab::add_scaled_button(wxWindow* parent,
                            ScalableButton** btn,
                            const std::string& icon_name,
                            const wxString& label/* = wxEmptyString*/,
                            long style /*= wxBU_EXACTFIT | wxNO_BORDER*/)
{
    *btn = new ScalableButton(parent, wxID_ANY, icon_name, label, wxDefaultSize, wxDefaultPosition, style, true);
    (*btn)->SetBackgroundColour(parent->GetBackgroundColour());
    m_scaled_buttons.push_back(*btn);
}

void Tab::add_border_hover_icon(wxWindow* parent, HoverBorderIcon** btn, const std::string& icon_name, const wxSize& icon_size)
{
    *btn = new HoverBorderIcon(parent, wxEmptyString, icon_name, wxDefaultPosition, icon_size, wxTE_PROCESS_ENTER);
    m_hover_border_icons.push_back(*btn);
}

void Tab::add_scaled_bitmap(wxWindow* parent,
                            ScalableBitmap& bmp,
                            const std::string& icon_name)
{
    bmp = ScalableBitmap(parent, icon_name);
    m_scaled_bitmaps.push_back(&bmp);
}

void Tab::load_initial_data()
{
    m_config = &m_presets->get_edited_preset().config;
    bool has_parent = m_presets->get_selected_preset_parent() != nullptr;
    m_bmp_non_system = has_parent ? &m_bmp_value_unlock : &m_bmp_white_bullet;
    m_ttg_non_system = has_parent ? &m_ttg_value_unlock : &m_ttg_white_bullet_ns;
    m_tt_non_system  = has_parent ? &m_tt_value_unlock  : &m_ttg_white_bullet_ns;
}

Slic3r::GUI::PageShp Tab::add_options_page(const wxString& title, const std::string& icon, bool is_extruder_pages /*= false*/)
{
    // Index of icon in an icon list $self->{icons}.
    auto icon_idx = 0;
    if (!icon.empty()) {
        icon_idx = (m_icon_index.find(icon) == m_icon_index.end()) ? -1 : m_icon_index.at(icon);
        if (icon_idx == -1) {
            // Add a new icon to the icon list.
            m_scaled_icons_list.push_back(ScalableBitmap(this, icon, 32, false, true));
            //m_icons->Add(m_scaled_icons_list.back().bmp());
            icon_idx = ++m_icon_count;
            m_icon_index[icon] = icon_idx;
        }

        if (m_category_icon.find(title) == m_category_icon.end()) {
            // Add new category to the category_to_icon list.
            m_category_icon[title] = icon;
        }
    }
    // Initialize the page.

    //BBS: GUI refactor
    PageShp page(new Page(m_page_view, title, icon_idx, this));
    //m_page_view->SetBackgroundColour(wxColor(0, 0, 255));
//	page->SetBackgroundStyle(wxBG_STYLE_SYSTEM);
#ifdef __WINDOWS__
//	page->SetDoubleBuffered(true);
#endif //__WINDOWS__

    if (dynamic_cast<TabPrint*>(this)) {
        page->m_split_multi_line = true;
        page->m_option_label_at_right = true;
    }

    if (!is_extruder_pages)
        m_pages.push_back(page);

    page->set_config(m_config);
    return page;
}

PageShp Tab::get_page(const wxString& title)
{
    for (PageShp page : m_pages) {
        if (page->title() == title)
            return page;
    }

    return nullptr;
}

// Names of categories is save in English always. We translate them only for UI.
// But category "Extruder n" can't be translated regularly (using _()), so
// just for this category we should splite the title and translate "Extruder" word separately
wxString Tab::translate_category(const wxString& title, Preset::Type preset_type)
{
    if (preset_type == Preset::TYPE_PRINTER && title.Contains("Extruder ")) {
        return _("Extruder") + title.SubString(8, title.Last());
    }
    return _(title);
}

void Tab::OnActivate()
{
    //BBS: GUI refactor
    //noUpdates seems not working
    //wxWindowUpdateLocker noUpdates(this);
/*#ifdef __WXOSX__
//    wxWindowUpdateLocker noUpdates(this);
    auto size = GetSizer()->GetSize();
    m_tmp_panel->GetSizer()->SetMinSize(size.x + m_size_move, size.y);
    Fit();
    m_size_move *= -1;
#endif // __WXOSX__*/

#ifdef __WXMSW__
    // Workaround for tooltips over Tree Controls displayed over excessively long
    // tree control items, stealing the window focus.
    //
    // In case the Tab was reparented from the MainFrame to the floating dialog,
    // the tooltip created by the Tree Control before reparenting is not reparented,
    // but it still points to the MainFrame. If the tooltip pops up, the MainFrame
    // is incorrectly focussed, stealing focus from the floating dialog.
    //
    // The workaround is to delete the tooltip control.
    // Vojtech tried to reparent the tooltip control, but it did not work,
    // and if the Tab was later reparented back to MainFrame, the tooltip was displayed
    // at an incorrect position, therefore it is safer to just discard the tooltip control
    // altogether.
    HWND hwnd_tt = TreeView_GetToolTips(m_tabctrl->GetHandle());
    if (hwnd_tt) {
	    HWND hwnd_toplevel 	= find_toplevel_parent(m_tabctrl)->GetHandle();
	    HWND hwnd_parent 	= ::GetParent(hwnd_tt);
	    if (hwnd_parent != hwnd_toplevel) {
	    	::DestroyWindow(hwnd_tt);
			TreeView_SetToolTips(m_tabctrl->GetHandle(), nullptr);
	    }
    }
#endif

    // BBS: select on first active
    if (!m_active_page)
        restore_last_select_item();

    update_process_extruder_switch(false);
    update_filament_nozzle_variant_switch(false);

    //BBS: GUI refactor
    m_page_view->Freeze();

    // create controls on active page
    activate_selected_page([](){});
    //BBS: GUI refactor
    //m_main_sizer->Layout();
    m_parent->Layout();

#ifdef _MSW_DARK_MODE
    // Because of DarkMode we use our own Notebook (inherited from wxSiplebook) instead of wxNotebook
    // And it looks like first Layout of the page doesn't update a size of the m_presets_choice
    // So we have to set correct size explicitely
   /* if (wxSize ok_sz = wxSize(35 * m_em_unit, m_presets_choice->GetBestSize().y);
        ok_sz != m_presets_choice->GetSize()) {
        m_presets_choice->SetMinSize(ok_sz);
        m_presets_choice->SetSize(ok_sz);
        GetSizer()->GetItem(size_t(0))->GetSizer()->Layout();
        if (wxGetApp().tabs_as_menu())
            m_presets_choice->update();
    }*/
#endif // _MSW_DARK_MODE
    Refresh();

    //BBS: GUI refactor
    m_page_view->Thaw();
}

void Tab::update_label_colours()
{
    m_default_text_clr = wxGetApp().get_label_clr_default();
    if (m_sys_label_clr == wxGetApp().get_label_clr_sys() && m_modified_label_clr == wxGetApp().get_label_clr_modified())
        return;
    m_sys_label_clr = wxGetApp().get_label_clr_sys();
    m_modified_label_clr = wxGetApp().get_label_clr_modified();

    //update options "decoration"
    for (const auto& opt : m_options_list)
    {
        const wxColour *color = &m_sys_label_clr;

        // value isn't equal to system value
        if ((opt.second & osSystemValue) == 0) {
            // value is equal to last saved
            if ((opt.second & osInitValue) != 0)
                color = &m_default_text_clr;
            // value is modified
            else
                color = &m_modified_label_clr;
        }
        if (opt.first == "printable_area"            ||
            opt.first == "compatible_prints"    || opt.first == "compatible_printers"           ) {
            if (Line* line = get_line(opt.first))
                line->set_label_colour(color);
            continue;
        }

        Field* field = get_field(opt.first);
        if (field == nullptr) continue;
        field->set_label_colour(color);
    }

    auto cur_item = m_tabctrl->GetFirstVisibleItem();
    if (cur_item < 0 || !m_tabctrl->IsVisible(cur_item))
        return;
    while (cur_item >= 0) {
        auto title = m_tabctrl->GetItemText(cur_item);
        for (auto page : m_pages)
        {
            if (translate_category(page->title(), m_type) != title)
                continue;

            const wxColor *clr = !page->m_is_nonsys_values ? &m_sys_label_clr :
                page->m_is_modified_values ? &m_modified_label_clr :
                (m_type < Preset::TYPE_COUNT ? &m_default_text_clr : &m_modified_label_clr);

            m_tabctrl->SetItemTextColour(cur_item, clr == &m_modified_label_clr ? clr : nullptr);
            break;
        }
        cur_item = m_tabctrl->GetNextVisible(cur_item);
    }

    decorate();
}

void Tab::decorate()
{
    for (const auto& opt : m_options_list)
    {
        Field*      field = nullptr;
        bool        option_without_field = false;
        const auto [base_key, source_index] = split_process_variant_option_id(opt.first);

        if (base_key == "printable_area" ||
            base_key == "compatible_prints" || base_key == "compatible_printers" ||
            base_key == "acceleration_limit_mess_enable" || base_key == "speed_limit_to_height_enable")
            option_without_field = true;

        if (!option_without_field) {
            field = get_field(base_key, source_index);
            if (!field)
                continue;
        }

        bool is_nonsys_value = false;
        bool is_modified_value = true;
        const ScalableBitmap* sys_icon  = &m_bmp_value_lock;
        const ScalableBitmap* icon      = &m_bmp_value_revert;

        const wxColour* color = m_is_default_preset ? &m_default_text_clr : &m_sys_label_clr;

        const wxString* sys_tt  = &m_tt_value_lock;
        const wxString* tt      = &m_tt_value_revert;

        // value isn't equal to system value
        if ((opt.second & osSystemValue) == 0) {
            is_nonsys_value = true;
            sys_icon = m_bmp_non_system;
            sys_tt = m_tt_non_system;
            // value is equal to last saved
            if ((opt.second & osInitValue) != 0)
                color = &m_default_text_clr;
            // value is modified
            else
                color = &m_modified_label_clr;
        }
        if ((opt.second & osInitValue) != 0)
        {
            is_modified_value = false;
            icon = &m_bmp_white_bullet;
            tt = &m_tt_white_bullet;
        }

        if (opt.first == "acceleration_limit_mess_enable") {
            auto iter = m_options_list.find("acceleration_limit_mess");
            if (iter != m_options_list.end() && (opt.second & osSystemValue) != 0) {
                if ((iter->second & osInitValue) != 0) {
                    color = &m_sys_label_clr;
                } else {
                    color = &m_modified_label_clr;
                }
            }
        } else if (opt.first == "speed_limit_to_height_enable") {
            auto iter = m_options_list.find("speed_limit_to_height");
            if (iter != m_options_list.end() && (opt.second & osSystemValue) != 0) {
                if ((iter->second & osInitValue) != 0) {
                    color = &m_sys_label_clr;
                } else {
                    color = &m_modified_label_clr;
                }
            }
        }

        if (option_without_field) {
            if (Line* line = get_line(opt.first)) {
                line->set_undo_bitmap(icon);
                line->set_undo_to_sys_bitmap(sys_icon);
                line->set_undo_tooltip(tt);
                line->set_undo_to_sys_tooltip(sys_tt);
                line->set_label_colour(color);
            }
            continue;
        }

        field->m_is_nonsys_value = is_nonsys_value;
        field->m_is_modified_value = is_modified_value;
        field->set_undo_bitmap(icon);
        //BBS: GUI refactor
        field->set_undo_to_sys_bitmap(sys_icon);
        field->set_undo_tooltip(tt);
        field->set_undo_to_sys_tooltip(sys_tt);
        field->set_label_colour(color);
        if (trace_pa_reset(base_key)) {
            ParameterSwitchTrace reset_trace("PAReset.decorate", field);
            reset_trace.note("ICON_ASSIGNED", " key=", opt.first, " tab=", this,
                             " status=", int(opt.second), " modified=", is_modified_value,
                             " nonsys=", is_nonsys_value, " undo_icon=", icon->name(),
                             " sys_icon=", sys_icon->name());
        }

        if (field->has_edit_ui())
            field->set_edit_bitmap(&m_bmp_edit_value);

    }

    if (m_active_page)
        m_active_page->refresh();
}

// Update UI according to changes
void Tab::update_changed_ui()
{
    if (m_postpone_update_ui)
        return;

    const bool shared_parameters = m_config != nullptr &&
        (m_type == Preset::TYPE_PRINTER || m_type == Preset::TYPE_PRINT || m_type == Preset::TYPE_FILAMENT) &&
        has_nozzle_type_parameters(*m_config);
    const bool deep_compare = (m_type == Slic3r::Preset::TYPE_PRINTER || m_type == Slic3r::Preset::TYPE_SLA_MATERIAL);
    auto dirty_options = m_presets->current_dirty_options(deep_compare);
    auto nonsys_options = m_presets->current_different_from_parent_options(deep_compare);

    // Compare vector rows by stable nozzle identity, including broadcast defaults.
    if (!shared_parameters && (m_type == Preset::TYPE_PRINT || m_type == Preset::TYPE_FILAMENT)) {
        const bool filament = m_type == Preset::TYPE_FILAMENT;
        const DynamicPrintConfig& edited_config = m_presets->get_edited_preset().config;
        auto normalize_variant_status = [&edited_config, filament](std::vector<std::string>& options,
                                                                    const DynamicPrintConfig& reference_config) {
            for (const std::string& key : filament ? filament_options_with_variant : print_options_with_variant) {
                if (!(filament ? is_filament_variant_option(key) : is_process_variant_option(key)) ||
                    !edited_config.has(key))
                    continue;
                std::vector<PresetVariantOptionDiff> differences;
                const bool compared = filament ?
                    compare_filament_variant_option_by_identity(reference_config, edited_config, key, differences) :
                    compare_process_variant_option_by_identity(reference_config, edited_config, key, differences);
                // An uncomparable table is not itself an edit. Keep the preset's
                // original difference result when row identities cannot be resolved.
                if (!compared)
                    continue;
                options.erase(std::remove(options.begin(), options.end(), key), options.end());
                if (!differences.empty())
                    options.emplace_back(key);
            }
        };
        normalize_variant_status(dirty_options, m_presets->get_selected_preset().config);
        if (const Preset* parent_preset = m_presets->get_selected_preset_parent())
            normalize_variant_status(nonsys_options, parent_preset->config);
    }
    if (m_type == Preset::TYPE_PRINTER && static_cast<TabPrinter*>(this)->m_printer_technology == ptFFF) {
        TabPrinter* tab = static_cast<TabPrinter*>(this);
        if (tab->m_initial_extruders_count != tab->m_extruders_count)
            dirty_options.emplace_back("extruders_count");
        if (tab->m_sys_extruders_count != tab->m_extruders_count)
            nonsys_options.emplace_back("extruders_count");
    }

    if ((m_type == Preset::TYPE_PRINT || m_type == Preset::TYPE_MODEL) && m_config != nullptr) {
        for (auto iter = m_options_list.begin(); iter != m_options_list.end();) {
            const auto [base_key, source_index] = split_process_variant_option_id(iter->first);
            if (source_index >= 0 && is_process_variant_option(base_key))
                iter = m_options_list.erase(iter);
            else
                ++iter;
        }
        const ProcessVariantTabState& state = process_variant_state(this);
        for (const std::string& option_key : print_options_with_variant) {
            if (!is_process_variant_option(option_key))
                continue;
            const auto* option = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(option_key));
            if (option == nullptr || option->empty())
                continue;
            if (state.groups.empty()) {
                m_options_list.emplace(option_key + "#0", m_opt_status_value);
                continue;
            }
            for (const ProcessVariantGroup& group : state.groups) {
                const size_t representative = group.config_indices.empty() || group.config_indices.front() < 0 ||
                        size_t(group.config_indices.front()) >= option->size()
                    ? 0 : size_t(group.config_indices.front());
                m_options_list.emplace(option_key + "#" + std::to_string(representative), m_opt_status_value);
            }
        }
    }

    if (!shared_parameters && m_type == Preset::TYPE_PRINTER && m_config != nullptr &&
        printer_uses_motion_variant_fields(*m_config)) {
        for (auto iter = m_options_list.begin(); iter != m_options_list.end();) {
            const auto [base_key, source_index] = split_process_variant_option_id(iter->first);
            if (source_index >= 0 && printer_options_with_variant_2.count(base_key) != 0)
                iter = m_options_list.erase(iter);
            else
                ++iter;
        }
        const PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(
            static_cast<TabPrinter*>(this));
        for (const std::string& option_key : printer_options_with_variant_2) {
            const auto* option = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(option_key));
            if (option == nullptr || option->empty())
                continue;
            if (state.motion_groups.empty()) {
                m_options_list.emplace(option_key + "#0", m_opt_status_value);
                continue;
            }
            for (const ProcessVariantGroup& group : state.motion_groups) {
                const size_t representative = group.config_indices.empty() || group.config_indices.front() < 0 ||
                        size_t(group.config_indices.front()) >= option->size()
                    ? 0 : size_t(group.config_indices.front());
                m_options_list.emplace(option_key + "#" + std::to_string(representative), m_opt_status_value);
            }
        }
    }

    for (auto& it : m_options_list)
        it.second = m_opt_status_value;

    for (auto opt_key : dirty_options)	m_options_list[opt_key] &= ~osInitValue;
    for (auto opt_key : nonsys_options)	m_options_list[opt_key] &= ~osSystemValue;

    // A style override from normal support is an implicit tree default while
    // the object is using a tree support type. Do not expose a reset action for
    // this value because the override is retained for switching back.
    const bool support_style_is_implicit_tree_default =
        m_config != nullptr && m_config->has("support_type") && m_config->has("support_style") &&
        is_tree(m_config->opt_enum<SupportType>("support_type")) &&
        (m_config->opt_enum<SupportMaterialStyle>("support_style") == smsGrid ||
         m_config->opt_enum<SupportMaterialStyle>("support_style") == smsSnug);
    update_custom_dirty();

    if (support_style_is_implicit_tree_default)
        m_options_list.erase("support_style");

    if (!shared_parameters && m_type == Preset::TYPE_FILAMENT && m_config != nullptr) {
        for (auto iter = m_options_list.begin(); iter != m_options_list.end();) {
            const auto [key, index] = split_process_variant_option_id(iter->first);
            if (index >= 0 && is_filament_variant_option(key))
                iter = m_options_list.erase(iter);
            else
                ++iter;
        }
        for (const std::string& key : filament_options_with_variant) {
            if (!is_filament_variant_option(key) || !m_config->has(key))
                continue;
            auto layout = get_multi_variant_input_layout(key);
            if (layout.empty())
                layout.emplace_back(0, wxString());
            for (const auto& row : layout)
                m_options_list[key + "#" + std::to_string(row.first)] = m_opt_status_value;

            auto update_status = [&](const DynamicPrintConfig& reference, int flag) {
                std::vector<PresetVariantOptionDiff> differences;
                const bool compared = compare_filament_variant_option_by_identity(reference, *m_config, key, differences);
                ParameterSwitchTrace reset_trace("PAReset.compare", this, trace_pa_reset(key) ? 4 : 6);
                if (trace_pa_reset(key)) {
                    reset_trace.note("RESULT", " key=", key, " baseline=", flag == osInitValue ? "initial" : "system",
                                     " compared=", compared, " differences=", differences.size(),
                                     " base_status=", int(m_options_list[key]),
                                     " selected=", m_presets->get_selected_preset().name,
                                     " edited=", m_presets->get_edited_preset().name);
                    trace_pa_config(reset_trace, "REFERENCE", reference, key);
                    trace_pa_config(reset_trace, "EDITED", *m_config, key);
                    for (const auto& difference : differences)
                        reset_trace.note("DIFFERENCE", " edited_index=", difference.edited_index,
                                         " reference_index=", difference.reference_index);
                }
                if (compared) {
                    for (const auto& difference : differences) {
                        auto status = m_options_list.find(key + "#" + std::to_string(difference.edited_index));
                        if (status != m_options_list.end())
                            status->second &= ~flag;
                    }
                } else if ((m_options_list[key] & flag) == 0) {
                    for (const auto& row : layout)
                        m_options_list[key + "#" + std::to_string(row.first)] &= ~flag;
                }
                if (trace_pa_reset(key))
                    for (const auto& row : layout)
                        reset_trace.note("ROW_STATUS", " key=", key, " index=", row.first,
                                         " status=", int(m_options_list[key + "#" + std::to_string(row.first)]));
            };
            update_status(m_presets->get_selected_preset().config, osInitValue);
            if (const Preset* parent = m_presets->get_selected_preset_parent())
                update_status(parent->config, osSystemValue);
        }
    }

    if (!shared_parameters && m_type == Preset::TYPE_PRINT) {
        const DynamicPrintConfig& edited_config = m_presets->get_edited_preset().config;
        const ProcessVariantTabState& state = process_variant_state(this);
        auto update_child_status = [this, &edited_config, &state](
                                       const DynamicPrintConfig& reference_config, int status_flag) {
            for (const std::string& option_key : print_options_with_variant) {
                if (!is_process_variant_option(option_key))
                    continue;
                const auto* edited_option = dynamic_cast<const ConfigOptionVectorBase*>(edited_config.option(option_key));
                if (edited_option == nullptr)
                    continue;
                std::vector<PresetVariantOptionDiff> differences;
                if (!compare_process_variant_option_by_identity(reference_config, edited_config, option_key, differences)) {
                    if ((m_options_list[option_key] & status_flag) == 0)
                        for (auto& entry : m_options_list) {
                            const auto [base_key, source_index] = split_process_variant_option_id(entry.first);
                            if (base_key == option_key && source_index >= 0)
                                entry.second &= ~status_flag;
                        }
                    continue;
                }
                for (const PresetVariantOptionDiff& difference : differences) {
                    size_t representative = difference.edited_index;
                    for (const ProcessVariantGroup& group : state.groups) {
                        const std::vector<size_t> group_indices = process_variant_group_source_indices(
                            edited_config, group, edited_option->size());
                        if (std::find(group_indices.begin(), group_indices.end(), difference.edited_index) != group_indices.end()) {
                            representative = group.config_indices.empty() || group.config_indices.front() < 0
                                ? 0 : size_t(group.config_indices.front());
                            break;
                        }
                    }
                    auto status = m_options_list.find(option_key + "#" + std::to_string(representative));
                    if (status != m_options_list.end())
                        status->second &= ~status_flag;
                }
            }
        };
        update_child_status(m_presets->get_selected_preset().config, osInitValue);
        if (const Preset* parent_preset = m_presets->get_selected_preset_parent())
            update_child_status(parent_preset->config, osSystemValue);
    }

    if (!shared_parameters && m_type == Preset::TYPE_PRINTER && m_config != nullptr &&
        printer_uses_motion_variant_fields(*m_config)) {
        const DynamicPrintConfig& edited_config = m_presets->get_edited_preset().config;
        const PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(
            static_cast<TabPrinter*>(this));
        auto update_motion_child_status = [this, &edited_config, &state](
                                              const DynamicPrintConfig& reference_config, int status_flag) {
            for (const std::string& option_key : printer_options_with_variant_2) {
                const auto* edited_option = dynamic_cast<const ConfigOptionVectorBase*>(edited_config.option(option_key));
                const auto* reference_option = dynamic_cast<const ConfigOptionVectorBase*>(reference_config.option(option_key));
                if (edited_option == nullptr || edited_option->empty())
                    continue;

                const std::vector<std::string> edited_values = edited_option->vserialize();
                const std::vector<std::string> reference_values = reference_option == nullptr
                    ? std::vector<std::string>() : reference_option->vserialize();
                if (state.motion_groups.empty()) {
                    if ((m_options_list[option_key] & status_flag) == 0)
                        m_options_list[option_key + "#0"] &= ~status_flag;
                    continue;
                }
                for (const ProcessVariantGroup& group : state.motion_groups) {
                    const size_t representative = group.config_indices.empty() || group.config_indices.front() < 0 ||
                            size_t(group.config_indices.front()) >= edited_option->size()
                        ? 0 : size_t(group.config_indices.front());
                    bool different = reference_values.empty() ||
                        (reference_option != nullptr && reference_option->type() != edited_option->type());
                    if (!different) {
                        const std::vector<size_t> group_indices = printer_motion_variant_group_source_indices(
                            edited_config, group, edited_option->size());
                        for (size_t index : group_indices) {
                            const size_t reference_index = std::min(index, reference_values.size() - 1);
                            if (edited_values[index] != reference_values[reference_index]) {
                                different = true;
                                break;
                            }
                        }
                    }
                    if (different) {
                        auto status = m_options_list.find(option_key + "#" + std::to_string(representative));
                        if (status != m_options_list.end())
                            status->second &= ~status_flag;
                    }
                }
            }
        };
        update_motion_child_status(m_presets->get_selected_preset().config, osInitValue);
        if (const Preset* parent_preset = m_presets->get_selected_preset_parent())
            update_motion_child_status(parent_preset->config, osSystemValue);
    }

    if (shared_parameters && m_preset_bundle != nullptr) {
        const NozzleParameterTable table = m_type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
            m_type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
        const auto& printer = m_preset_bundle->printers.get_edited_preset().config;
        const auto make_comparison = [&](const DynamicPrintConfig& reference) {
            return NozzleParameterComparison(reference, table == NozzleParameterTable::Printer ? reference : printer,
                                             *m_config, printer, table);
        };
        const auto initial = make_comparison(m_presets->get_selected_preset().config);
        std::optional<NozzleParameterComparison> system;
        if (const Preset* parent = m_presets->get_selected_preset_parent())
            system.emplace(make_comparison(parent->config));
        for (const std::string& key : m_config->keys()) {
            if (nozzle_parameter_option_stride(*m_config, table, key) == 0)
                continue;
            const auto* values = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(key));
            if (values == nullptr)
                continue;
            for (auto it = m_options_list.begin(); it != m_options_list.end();) {
                const auto id = split_process_variant_option_id(it->first);
                if (id.first == key && id.second >= 0)
                    it = m_options_list.erase(it);
                else
                    ++it;
            }
            m_options_list[key] = m_opt_status_value;
            for (size_t index = 0; index < values->size(); ++index)
                m_options_list[key + "#" + std::to_string(index)] = m_opt_status_value;
            const auto compare = [&](const NozzleParameterComparison& comparison, int flag) {
                std::vector<PresetVariantOptionDiff> differences;
                const bool compared = comparison.compare(key, differences);
                if (!compared) {
                    // A malformed identity must not make every row appear edited.
                    const auto& raw = flag == osInitValue ? dirty_options : nonsys_options;
                    for (const std::string& option : raw) {
                        const auto id = split_process_variant_option_id(option);
                        if (id.first == key) {
                            m_options_list[key] &= ~flag;
                            if (id.second >= 0)
                                m_options_list[option] &= ~flag;
                        }
                    }
                    return;
                }
                for (const auto& difference : differences) {
                    m_options_list[key] &= ~flag;
                    m_options_list[key + "#" + std::to_string(difference.edited_index)] &= ~flag;
                }
            };
            compare(initial, osInitValue);
            if (system)
                compare(*system, osSystemValue);
        }
    }

    if (m_type == Preset::TYPE_PRINT && m_config != nullptr &&
        has_nozzle_type_parameters(*m_config)) {
        // Common process values keep one source value, but their existing input
        // is a MultiVariantField with one child. Decorate that child from the
        // common value's status instead of leaving its reset icon always clean.
        for (const std::string& key : print_options_with_variant) {
            if (nozzle_type_parameter_storage(NozzleParameterTable::Process, key) != NozzleTypeParameterStorage::Common)
                continue;
            const auto* values = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(key));
            if (values != nullptr && values->size() == 1)
                m_options_list[key + "#0"] = m_options_list[key];
        }
    }

    if (shared_parameters && m_type == Preset::TYPE_PRINTER && printer_uses_shared_extruder_page(*m_config)) {
        // A reset can replace N distinct offsets with one compact value. Compare both directions
        // so a change confined to slots 2..N also decorates the shared editor.
        const auto* edited = m_config->option<ConfigOptionPoints>("extruder_offset");
        const auto differs = [edited](const DynamicPrintConfig& reference) {
            const auto* saved = reference.option<ConfigOptionPoints>("extruder_offset");
            if (!edited || edited->empty() || !saved || saved->empty())
                return false;
            for (size_t slot = 0; slot < std::max(edited->size(), saved->size()); ++slot)
                if (edited->get_at(slot) != saved->get_at(slot))
                    return true;
            return false;
        };
        int& status = m_options_list["extruder_offset"];
        status = m_opt_status_value;
        if (differs(m_presets->get_selected_preset().config))
            status &= ~osInitValue;
        if (const auto* parent = m_presets->get_selected_preset_parent(); parent && differs(parent->config))
            status &= ~osSystemValue;
    }

    decorate();

    // The application event queue can outlive this tab.
    wxWeakRef<Tab> weak_tab(this);
    wxTheApp->CallAfter([weak_tab]() {
        Tab* tab = weak_tab.get();
        if (tab && !tab->IsBeingDeleted() && tab->parent())
            tab->update_changed_tree_ui();
    });
    // BBS:
    update_undo_buttons();
}

void Tab::init_options_list()
{
    if (!m_options_list.empty())
        m_options_list.clear();

    for (const std::string& opt_key : m_config->keys())
        m_options_list.emplace(opt_key, m_opt_status_value);
}

template<class T>
void add_correct_opts_to_options_list(const std::string &opt_key, std::map<std::string, int>& map, Tab *tab, const int& value)
{
    T *opt_cur = static_cast<T*>(tab->m_config->option(opt_key));
    for (size_t i = 0; i < opt_cur->values.size(); i++)
        map.emplace(opt_key + "#" + std::to_string(i), value);
}

void TabPrinter::init_options_list()
{
    if (!m_options_list.empty())
        m_options_list.clear();

    for (const std::string& opt_key : m_config->keys())
    {
        if (opt_key == "printable_area" || opt_key == "bed_exclude_area" || opt_key == "thumbnails") {
            m_options_list.emplace(opt_key, m_opt_status_value);
            continue;
        }
        switch (m_config->option(opt_key)->type())
        {
        case coInts:	add_correct_opts_to_options_list<ConfigOptionInts		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coBools:	add_correct_opts_to_options_list<ConfigOptionBools		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coFloats:	add_correct_opts_to_options_list<ConfigOptionFloats		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coStrings:	add_correct_opts_to_options_list<ConfigOptionStrings	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPercents:add_correct_opts_to_options_list<ConfigOptionPercents	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPoints:	add_correct_opts_to_options_list<ConfigOptionPoints		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        // BBS
        case coEnums:   add_correct_opts_to_options_list<ConfigOptionInts       >(opt_key, m_options_list, this, m_opt_status_value);   break;
        default:		m_options_list.emplace(opt_key, m_opt_status_value);		break;
        }
    }
    if (m_printer_technology == ptFFF)
        m_options_list.emplace("extruders_count", m_opt_status_value);
}

void TabPrinter::msw_rescale()
{
    Tab::msw_rescale();

    if (m_reset_to_filament_color)
        m_reset_to_filament_color->msw_rescale();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
}

void TabSLAMaterial::init_options_list()
{
    if (!m_options_list.empty())
        m_options_list.clear();

    for (const std::string& opt_key : m_config->keys())
    {
        if (opt_key == "compatible_prints" || opt_key == "compatible_printers") {
            m_options_list.emplace(opt_key, m_opt_status_value);
            continue;
        }
        switch (m_config->option(opt_key)->type())
        {
        case coInts:	add_correct_opts_to_options_list<ConfigOptionInts		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coBools:	add_correct_opts_to_options_list<ConfigOptionBools		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coFloats:	add_correct_opts_to_options_list<ConfigOptionFloats		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coStrings:	add_correct_opts_to_options_list<ConfigOptionStrings	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPercents:add_correct_opts_to_options_list<ConfigOptionPercents	>(opt_key, m_options_list, this, m_opt_status_value);	break;
        case coPoints:	add_correct_opts_to_options_list<ConfigOptionPoints		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        // BBS
        case coEnums:	add_correct_opts_to_options_list<ConfigOptionInts		>(opt_key, m_options_list, this, m_opt_status_value);	break;
        default:		m_options_list.emplace(opt_key, m_opt_status_value);		break;
        }
    }
}

void Tab::get_sys_and_mod_flags(const std::string& opt_key, bool& sys_page, bool& modified_page)
{
    auto opt = m_options_list.find(opt_key);
    if (opt == m_options_list.end())
        return;

    if (sys_page) sys_page = (opt->second & osSystemValue) != 0;
    modified_page |= (opt->second & osInitValue) == 0;
}

void Tab::update_changed_tree_ui()
{
    if (m_options_list.empty()) {
        if (m_type == Preset::Type::TYPE_PLATE) {
            for (auto page : m_pages) {
                page->m_is_nonsys_values = false;
            }
        }
        return;
    }
    auto cur_item = m_tabctrl->GetFirstVisibleItem();
    if (cur_item < 0 || !m_tabctrl->IsVisible(cur_item))
        return;

    auto selected_item = m_tabctrl->GetSelection();
    auto selection = selected_item >= 0 ? m_tabctrl->GetItemText(selected_item) : "";

    while (cur_item >= 0) {
        auto title = m_tabctrl->GetItemText(cur_item);
        for (auto page : m_pages)
        {
            if (translate_category(page->title(), m_type) != title)
                continue;
            bool sys_page = true;
            bool modified_page = false;
            if (page->title() == "General") {
                std::initializer_list<const char*> optional_keys{ "extruders_count", "printable_area" };
                for (auto &opt_key : optional_keys) {
                    get_sys_and_mod_flags(opt_key, sys_page, modified_page);
                }
            }
            if (page->title() == "Dependencies") {
                if (m_type == Slic3r::Preset::TYPE_PRINTER) {
                    sys_page = m_presets->get_selected_preset_parent() != nullptr;
                    modified_page = false;
                } else {
                    if (m_type == Slic3r::Preset::TYPE_FILAMENT || m_type == Slic3r::Preset::TYPE_SLA_MATERIAL)
                        get_sys_and_mod_flags("compatible_prints", sys_page, modified_page);
                    get_sys_and_mod_flags("compatible_printers", sys_page, modified_page);
                }
            }
            for (auto group : page->m_optgroups)
            {
                if (!sys_page && modified_page)
                    break;
                for (const auto &kvp : group->opt_map()) {
                    // Mode-dependent hidden rows have no visible reset marker.
                    // Do not let them alone mark the category as modified.
                    bool conditionally_hidden = false;
                    for (const Line& line : group->get_lines()) {
                        for (const Option& option : line.get_options()) {
                            if (option.opt_id == kvp.first) {
                                conditionally_hidden = !line.toggle_visible || !option.toggle_visible;
                                break;
                            }
                        }
                        if (conditionally_hidden)
                            break;
                    }
                    if (conditionally_hidden)
                        continue;
                    // Process variant pages expose the selected row through the
                    // field index, while update_changed_ui() records the status
                    // under the base option key for the active variant.
                    const bool use_process_variant_status =
                        (m_type == Preset::TYPE_PRINTER && page->title() == L("Extruder") &&
                         nozzle_type_parameter_storage(NozzleParameterTable::Printer, kvp.second.first) == NozzleTypeParameterStorage::Type) ||
                        (m_type == Preset::TYPE_PRINT && is_process_variant_option(kvp.second.first)) ||
                        (m_type == Preset::TYPE_FILAMENT && is_filament_variant_option(kvp.second.first));
                    const std::string status_key = use_process_variant_status || kvp.second.second < 0
                        ? kvp.second.first
                        : kvp.second.first + "#" + std::to_string(kvp.second.second);
                    get_sys_and_mod_flags(status_key, sys_page, modified_page);
                }
            }

            //m_sys_label_clr = wxColor(255, 0, 0);
            // Unsaved changes come first: a value changed back to the parent preset's is still unsaved, and with
            // DISABLE_UNDO_SYS the "same as system" state has no other mark, so it must not hide the change.
            const wxColor *clr = modified_page ? &m_modified_label_clr :
                                 sys_page ? (m_is_default_preset ? &m_default_text_clr : &m_sys_label_clr) :
                                 m_type >= Preset::TYPE_COUNT ? &m_modified_label_clr : &m_default_text_clr;

            if (page->set_item_colour(clr))
                m_tabctrl->SetItemTextColour(cur_item, clr == &m_modified_label_clr ? clr : nullptr);

            page->m_is_nonsys_values = !sys_page;
            page->m_is_modified_values = modified_page;

            if (selection == title) {
                m_is_nonsys_values = page->m_is_nonsys_values;
                m_is_modified_values = page->m_is_modified_values;
            }
            break;
        }
        auto next_item = m_tabctrl->GetNextVisible(cur_item);
        cur_item = next_item;
    }
}

void Tab::update_undo_buttons()
{
    // BBS: restore all pages in preset
    const bool dirty = m_presets->get_edited_preset().is_dirty;
    if (auto* button = dynamic_cast<HoverBorderIcon*>(m_undo_btn))
        button->setEnable(dirty);
    else
        static_cast<ScalableButton*>(m_undo_btn)->SetBitmap_(dirty ? m_bmp_value_revert.name() : m_bmp_white_bullet.name());
    m_undo_to_sys_btn-> SetBitmap_(m_is_nonsys_values   ? (*m_bmp_non_system).name() : m_bmp_value_lock.name());

    m_undo_btn->SetToolTip(dirty ? _L("Click to reset all settings to the last saved preset.") : m_ttg_white_bullet);
    m_undo_to_sys_btn->SetToolTip(m_is_nonsys_values ? *m_ttg_non_system : m_ttg_value_lock);

    m_undo_btn->Enable(dirty);
    // The sidebar has no disabled undo bitmap. Release its slot while the preset is clean.
    if (m_presets_choice && is_sidebar_process_preset(*this, m_type)) {
        if (m_undo_btn->Show(dirty && m_presets_choice->IsShown()))
            m_top_panel->Layout();
    }

    ParamsPanel* app_params_panel = wxGetApp().params_panel();
    ParamsPanel* parent_params_panel = dynamic_cast<ParamsPanel*>(GetParent());
    if (app_params_panel)
        app_params_panel->notify_config_changed();
    if (parent_params_panel && parent_params_panel != app_params_panel)
        parent_params_panel->notify_config_changed();
}

void Tab::on_roll_back_value(const bool to_sys /*= true*/)
{
    // BBS: restore all pages in preset
    // if (!m_active_page) return;

    int os;
    if (to_sys)	{
        if (!m_is_nonsys_values) return;
        os = osSystemValue;
    }
    else {
        // BBS: restore all pages in preset
        if (!m_presets->get_edited_preset().is_dirty) return;
        os = osInitValue;
    }

    m_postpone_update_ui = true;

    // BBS: restore all preset
    for (auto page : m_pages)
    for (auto group : page->m_optgroups) {
        if (group->title == "Capabilities") {
            if ((m_options_list["extruders_count"] & os) == 0)
                to_sys ? group->back_to_sys_value("extruders_count") : group->back_to_initial_value("extruders_count");
        }
        if (group->title == "Size and coordinates") {
            if ((m_options_list["printable_area"] & os) == 0) {
                to_sys ? group->back_to_sys_value("printable_area") : group->back_to_initial_value("printable_area");
                load_key_value("printable_area", true/*some value*/, true);
            }
        }
        //if (group->title == "Profile dependencies") {
        //    // "compatible_printers" option doesn't exists in Printer Settimgs Tab
        //    if (m_type != Preset::TYPE_PRINTER && (m_options_list["compatible_printers"] & os) == 0) {
        //        to_sys ? group->back_to_sys_value("compatible_printers") : group->back_to_initial_value("compatible_printers");
        //        load_key_value("compatible_printers", true/*some value*/, true);

        //        bool is_empty = m_config->option<ConfigOptionStrings>("compatible_printers")->values.empty();
        //        m_compatible_printers.checkbox->SetValue(is_empty);
        //        is_empty ? m_compatible_printers.btn->Disable() : m_compatible_printers.btn->Enable();
        //    }
        //    // "compatible_prints" option exists only in Filament Settimgs and Materials Tabs
        //    if ((m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_SLA_MATERIAL) && (m_options_list["compatible_prints"] & os) == 0) {
        //        to_sys ? group->back_to_sys_value("compatible_prints") : group->back_to_initial_value("compatible_prints");
        //        load_key_value("compatible_prints", true/*some value*/, true);

        //        bool is_empty = m_config->option<ConfigOptionStrings>("compatible_prints")->values.empty();
        //        m_compatible_prints.checkbox->SetValue(is_empty);
        //        is_empty ? m_compatible_prints.btn->Disable() : m_compatible_prints.btn->Enable();
        //    }
        //}
        for (const auto &kvp : group->opt_map()) {
            const std::string status_key = kvp.second.second < 0
                ? kvp.second.first
                : kvp.second.first + "#" + std::to_string(kvp.second.second);
            if ((m_options_list[status_key] & os) == 0)
                to_sys ? group->back_to_sys_value(kvp.first) : group->back_to_initial_value(kvp.first);
        }
    }

    // BBS: restore all pages in preset
    m_presets->discard_current_changes();
    // Reset may restore different offsets for the individual nozzles.
    if (m_type == Preset::TYPE_FILAMENT ||
        (m_type == Preset::TYPE_PRINTER && m_active_page && m_active_page->title() == L("Extruder") &&
         m_config && printer_uses_shared_extruder_page(*m_config)))
        reload_config();

    m_postpone_update_ui = false;

    // When all values are rolled, then we have to update whole tab in respect to the reverted values
    update();
    if (m_active_page)
        m_active_page->update_visibility(m_mode, true);

    // BBS: restore all pages in preset, update_dirty also update combobox
    update_dirty();
}

// Update the combo box label of the selected preset based on its "dirty" state,
// comparing the selected preset config with $self->{config}.
void Tab::update_dirty()
{
    if (m_postpone_update_ui)
        return;

    if (m_presets_choice) {
        m_presets_choice->update_dirty();
        on_presets_changed();
    } else {
        m_presets->update_dirty();
    }
    update_changed_ui();
}

void Tab::update_tab_ui(bool update_plater_presets)
{
    if (m_presets_choice) {
        m_presets_choice->update();
        if (update_plater_presets)
            on_presets_changed();
    }
}

// Load a provied DynamicConfig into the tab, modifying the active preset.
// This could be used for example by setting a Wipe Tower position by interactive manipulation in the 3D view.
void Tab::load_config(const DynamicPrintConfig& config)
{
    bool modified = 0;
    for(auto opt_key : m_config->diff(config)) {
        m_config->set_key_value(opt_key, config.option(opt_key)->clone());
        modified = 1;
        if (opt_key == "enable_mixed_color_sublayer") {
            auto new_opt = config.option<ConfigOptionBool>(opt_key);
        }
    }
    if (modified) {
        update_dirty();
        //# Initialize UI components with the config values.
        reload_config();
        update();
    }
}

// Reload current $self->{config} (aka $self->{presets}->edited_preset->config) into the UI fields.
void Tab::reload_config()
{
    if (m_active_page)
        m_active_page->reload_config();
}

void Tab::update_mode(const int mode)
{
    if (mode == -1) {
        m_mode = wxGetApp().get_mode();
    } else {
        m_mode = static_cast<ConfigOptionMode>(mode);
    }

    //BBS: GUI refactor
    // update mode for ModeSizer
    //if (m_mode_sizer)
    //    m_mode_sizer->SetMode(m_mode);

    if (m_type == Preset::TYPE_PRINTER && m_config && printer_uses_shared_extruder_page(*m_config))
        static_cast<TabPrinter*>(this)->refresh_nozzle_variant_ui(false);
    update_visibility();
    toggleByUserMode();
    update_changed_tree_ui();
}

void Tab::update_visibility()
{
    Freeze(); // There is needed Freeze/Thaw to avoid a flashing after Show/Layout

    for (auto page : m_pages)
        page->update_visibility(m_mode, page.get() == m_active_page);
    update_support_options_visibility();
    rebuild_page_tree();

    if (m_type == Preset::TYPE_SLA_PRINT)
        update_description_lines();

    update_process_extruder_switch_visibility();

    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
    Thaw();
}

void Tab::msw_rescale()
{
    discard_inactive_process_pages(*this, m_pages, m_active_page);
    m_em_unit = em_unit(m_parent);

    if (!is_sidebar_process_preset(*this, m_type))
        m_top_sizer->SetMinSize(-1, 3 * m_em_unit);

    //BBS: GUI refactor
    //if (m_mode_sizer)
    //    m_mode_sizer->msw_rescale();
    if (m_presets_choice)
        m_presets_choice->msw_rescale();

    if (m_type != Preset::TYPE_FILAMENT && m_type != Preset::TYPE_PRINTER)
        m_tabctrl->SetMinSize(wxSize(20 * m_em_unit, -1));

    // rescale buttons and cached bitmaps
    for (const auto btn : m_scaled_buttons)
        btn->msw_rescale();
    for (const auto bmp : m_scaled_bitmaps)
        bmp->msw_rescale();
    for(const auto icon : m_hover_border_icons)
        icon->msw_rescale();

    if (m_mode_view) {
        if (m_mode_view->GetParent() && m_mode_view->GetParent()->GetName() == "preset_editor_title_bar") {
            const wxSize toggle_size = m_mode_view->FromDIP(wxSize(34, 18));
            m_mode_view->SetMinSize(toggle_size);
            m_mode_view->InvalidateBestSize();
            m_mode_view->SetSize(toggle_size);
            m_mode_view->GetParent()->Layout();
            m_mode_view->Refresh(false);
        } else {
            m_mode_view->Rescale();
        }
    }
    if (m_process_variant_switch)
        m_process_variant_switch->Rescale();

    if (m_detach_preset_btn)
        m_detach_preset_btn->msw_rescale();

    // rescale icons for tree_ctrl
    for (ScalableBitmap& bmp : m_scaled_icons_list)
        bmp.msw_rescale();
    // recreate and set new ImageList for tree_ctrl
    m_icons->RemoveAll();
    m_icons = new wxImageList(m_scaled_icons_list.front().bmp().GetWidth(), m_scaled_icons_list.front().bmp().GetHeight(), false);
    for (ScalableBitmap& bmp : m_scaled_icons_list)
        //m_icons->Add(bmp.bmp());
    m_tabctrl->AssignImageList(m_icons);

    // Rescale only the active page. Some hidden pages contain controls that are
    // not safe to lay out until the page has been activated.
    if (m_active_page)
        m_active_page->msw_rescale();
    m_last_page_dpi = m_page_view ? m_page_view->GetDPI() : GetDPI();

    m_tabctrl->Rescale();

    if (m_wcb_choiceVendor)
        m_wcb_choiceVendor->msw_rescale();
    if (m_wcb_choicePrintType)
        m_wcb_choicePrintType->msw_rescale();
    if (m_preset_filters) {
        if (m_preset_filters->GetParent() != m_top_panel) {
            rescale_preset_filters();
        } else {
            m_preset_filters->InvalidateBestSize();
            m_preset_filters->Layout();
            m_preset_filters->Fit();
        }
    }

    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
}

void TabFilament::sys_color_changed()
{
    Tab::sys_color_changed();
}

void Tab::sys_color_changed()
{
    discard_inactive_process_pages(*this, m_pages, m_active_page);
    if (m_presets_choice)
        m_presets_choice->sys_color_changed();

    // update buttons and cached bitmaps
    for (const auto btn : m_scaled_buttons)
        btn->msw_rescale();
    for (const auto bmp : m_scaled_bitmaps)
        bmp->msw_rescale();
    for(const auto icon : m_hover_border_icons)
    {
        icon->msw_rescale();
        icon->on_sys_color_changed(wxGetApp().dark_mode());
    }

    bool is_dark = wxGetApp().dark_mode();
    m_btn_save_preset->SetBitmap_(is_dark ?  "save_dark_default" : "save_light_default");  
    m_btn_delete_preset->SetBitmap_(is_dark ? "cross" : "cross_light");  
    if (m_top_panel) {
        m_top_panel->SetBackgroundColour(settings_panel_background(m_top_panel, preset_top_panel_colour()));
        m_top_panel->Refresh();
    }
    m_btn_search->SetBitmap_(preset_search_icon_name());

    if (m_detach_preset_btn)
        m_detach_preset_btn->msw_rescale();

    // Tree icons are no longer added to m_icons; avoid rescaling unused bitmaps
    // and recreating an empty wxImageList on every theme switch.

    // Colors for ui "decoration"
    update_label_colours();
#ifdef _WIN32
    wxWindowUpdateLocker noUpdates(this);
    //BBS: GUI refactor
    //if (m_mode_sizer)
    //    m_mode_sizer->msw_rescale();
    wxGetApp().UpdateDarkUI(this);
    wxGetApp().UpdateDarkUI(m_tabctrl);
#endif
    if (m_process_variant_switch)
        m_process_variant_switch->sys_color_changed();

    update_changed_tree_ui();

    // update options_groups
    if (m_active_page)
        m_active_page->sys_color_changed();
    update_settings_panel_backgrounds(this);
    if (m_parent && m_parent->is_active_and_shown_tab((wxPanel*)this)) {
        update_settings_panel_backgrounds(m_page_view, true);
        m_parent->Layout();
    }
}

Field* Tab::get_field(const t_config_option_key& opt_key, int opt_index/* = -1*/) const
{
    return m_active_page ? m_active_page->get_field(opt_key, opt_index) : nullptr;
}

Line* Tab::get_line(const t_config_option_key& opt_key)
{
    return m_active_page ? m_active_page->get_line(opt_key) : nullptr;
}

std::pair<OG_CustomCtrl*, bool*> Tab::get_custom_ctrl_with_blinking_ptr(const t_config_option_key& opt_key, int opt_index/* = -1*/)
{
    if (!m_active_page)
        return {nullptr, nullptr};

    std::pair<OG_CustomCtrl*, bool*> ret = {nullptr, nullptr};

    for (auto opt_group : m_active_page->m_optgroups) {
        ret = opt_group->get_custom_ctrl_with_blinking_ptr(opt_key, opt_index);
        if (ret.first && ret.second)
            break;
    }
    return ret;
}

Field* Tab::get_field(const t_config_option_key& opt_key, Page** selected_page, int opt_index/* = -1*/)
{
    Field* field = nullptr;
    for (auto page : m_pages) {
        field = page->get_field(opt_key, opt_index);
        if (field != nullptr) {
            *selected_page = page.get();
            return field;
        }
    }
    return field;
}

void Tab::toggle_option(const std::string& opt_key, bool toggle, int opt_index/* = -1*/)
{
    if (!m_active_page)
        return;

    Field* field = m_active_page->get_field(opt_key, opt_index);
    if (field)
        field->toggle(toggle);
}

void Tab::toggleByUserMode()
{
    if (!m_active_page)
        return;

    if (Slic3r::GUI::wxGetApp().isAlpha())
    {
        return;
    }

    std::string factoryrMode = Slic3r::GUI::wxGetApp().app_config->get("is_factory_mode");
    bool isFactoryrMode = factoryrMode == "true";
    //if(isFactoryrMode)
    //    return;

    const std::map<std::string, std::string> keys = Slic3r::GUI::wxGetApp().getUserKeys();
    if (keys.empty())
    {
        return;
    }

    auto vtp = wxGetApp().preset_bundle->get_current_vendor_type();
    bool lockCrealityFields = vtp == VendorType::Creality && !isFactoryrMode;

    // Enumerate the fields that actually exist on this page instead of probing
    // key names: per-extruder options carry a "#n" suffix whose index is not
    // bounded, so let the page decide what exists.
    for (auto opt_group : m_active_page->m_optgroups)
    {
        for (const auto& field_entry : opt_group->fields())
        {
            const auto it = keys.find(GUI_App::strip_extruder_index_suffix(field_entry.first));
            if (it == keys.end() || it->second != "1")
            {
                continue;
            }

            Field* field = field_entry.second.get();
            if (lockCrealityFields)
            {
                field->toggle(false);
            }
            else
            {
                field->initField();
            }
        }
    }
}

void Tab::toggle_line(const std::string &opt_key, bool toggle)
{
    if (!m_active_page) return;
    Line *line = m_active_page->get_line(opt_key);
    if (line) line->toggle_visible = toggle;
};

void Tab::update_support_options_visibility()
{
    Page* support_page = nullptr;
    Page* others_page  = nullptr;
    for (auto& page : m_pages) {
        if (page) {
            if (page->title() == L("Support"))
                support_page = page.get();
            else if (page->title() == L("Others"))
                others_page = page.get();
        }
    }
    if (support_page == nullptr)
        return;

    const bool is_belt_machine = wxGetApp().preset_bundle->machine_is_belt();
    auto toggle_line_in_support = [support_page](const char* key, bool visible) {
        if (Line* line = support_page->get_line(key))
            line->toggle_visible = visible;
    };

    toggle_line_in_support("support_type", !is_belt_machine);

    for (const char* key : { "raft_layers", "raft_contact_distance" })
        toggle_line_in_support(key, !is_belt_machine);

    for (const char* key : { "support_filament", "support_interface_filament", "support_interface_not_for_body" })
        toggle_line_in_support(key, !is_belt_machine);

    static const char* advanced_keys[] = {
        "raft_first_layer_density",
        "raft_first_layer_expansion",
        //"support_top_z_distance",
        "support_bottom_z_distance",
        "tree_support_wall_count",
        "support_base_pattern_spacing",
        "support_angle",
        "support_interface_top_layers",
        "support_interface_bottom_layers",
        "support_interface_min_area",
        "support_interface_spacing",
        "support_bottom_interface_spacing",
        "support_expansion",
        "support_object_xy_distance",
        "support_object_first_layer_gap",
        "support_xy_overrides_z",
        "bridge_no_support",
        "max_bridge_length",
        "independent_support_layer_height",
        "ironing_support_layer",
        "tree_hybrid_cross_height"
    };
    for (const char* key : advanced_keys)
        toggle_line_in_support(key, !is_belt_machine);

    toggle_line_in_support("support_base_pattern", true);
    toggle_line_in_support("support_interface_pattern", true);
    toggle_line_in_support("support_top_z_distance", true);
    //toggle_line_in_support("support_bottom_z_distance", true);

    if (others_page) {
        auto toggle_line_in_others = [others_page](const char* key, bool visible) {
            if (Line* line = others_page->get_line(key))
                line->toggle_visible = visible;
        };

        toggle_line_in_others("print_sequence", !is_belt_machine);

        for (const char* key : { "skirt_type", "skirt_loops", "min_skirt_length",
                                 "skirt_distance", "skirt_height", "skirt_speed",
                                 "draft_shield" })
            toggle_line_in_others(key, !is_belt_machine);

        for (const char* key : { "brim_type", "brim_width", "brim_object_gap",
                                 "brim_ears_max_angle", "brim_ears_detection_length" })
            toggle_line_in_others(key, !is_belt_machine);

        for (const char* key : { "fuzzy_skin", "fuzzy_skin_point_distance",
                                 "fuzzy_skin_thickness", "fuzzy_skin_first_layer" })
            toggle_line_in_others(key, !is_belt_machine);
    }
}

// To be called by custom widgets, load a value into a config,
// update the preset selection boxes (the dirty flags)
// If value is saved before calling this function, put saved_value = true,
// and value can be some random value because in this case it will not been used
void Tab::load_key_value(const std::string& opt_key, const boost::any& value, bool saved_value /*= false*/)
{
    if (!saved_value) change_opt_value(*m_config, opt_key, value);
    // Mark the print & filament enabled if they are compatible with the currently selected preset.
    if (opt_key == "compatible_printers" || opt_key == "compatible_prints") {
        // Don't select another profile if this profile happens to become incompatible.
        m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
    }
    if (m_presets_choice)
        m_presets_choice->update_dirty();
    on_presets_changed();
    update();
}

static wxString support_combo_value_for_config(const DynamicPrintConfig &config, bool is_fff)
{
    const std::string support         = is_fff ? "enable_support"                 : "supports_enable";
    const std::string buildplate_only = is_fff ? "support_on_build_plate_only" : "support_buildplate_only";

    // BBS
#if 0
    return
        ! config.opt_bool(support) ?
            _("None") :
            (is_fff && !config.opt_bool("support_material_auto")) ?
                _("For support enforcers only") :
                (config.opt_bool(buildplate_only) ? _("Support on build plate only") :
                                                    _("Everywhere"));
#else
    if (config.opt_bool(support)) {
         return (config.opt_bool(buildplate_only) ? _L("Support on build plate only") : _L("Everywhere"));
    } else {
        return _L("For support enforcers only");
    }
#endif
}

static wxString pad_combo_value_for_config(const DynamicPrintConfig &config)
{
    return config.opt_bool("pad_enable") ? (config.opt_bool("pad_around_object") ? _L("Around object") : _L("Below object")) : _L("None");
}

static bool read_bool_value(const boost::any& value, bool& out)
{
    if (value.empty())
        return false;
    if (value.type() == typeid(bool)) {
        out = boost::any_cast<bool>(value);
        return true;
    }
    if (value.type() == typeid(int)) {
        out = boost::any_cast<int>(value) != 0;
        return true;
    }
    if (value.type() == typeid(unsigned char)) {
        out = boost::any_cast<unsigned char>(value) != 0;
        return true;
    }
    return false;
}

static bool current_printer_in_plate_toolchange()
{
    if (wxGetApp().preset_bundle == nullptr)
        return false;
    const auto& printer = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    return printer.has("prime_tower_toolchange_at_start") && printer.opt_bool("prime_tower_toolchange_at_start");
}

static bool has_no_tower_flush_conflict(const DynamicPrintConfig& process)
{
    const auto count = wxGetApp().preset_bundle->filament_presets.size();
    if (count <= 1 || !current_printer_in_plate_toolchange())
        return false;
    if (no_tower_exclusion_conflict(process, true, count))
        return true;

    // A plate can disable the tower and an object can opt into a receiver independently.
    const t_config_option_keys keys{"enable_prime_tower", "timelapse_type", "flush_into_support",
                                    "flush_into_skeleton", "flush_into_objects"};
    for (auto* plate : wxGetApp().plater()->get_partplate_list().get_plate_list()) {
        if (!plate)
            continue;
        DynamicPrintConfig parent;
        parent.apply_only(process, keys, true);
        parent.apply_only(*plate->config(), keys, true);
        if (no_tower_exclusion_conflict(parent, true, count))
            return true;
        for (const auto* object : plate->get_objects_on_this_plate()) {
            if (!object)
                continue;
            auto effective = parent;
            effective.apply_only(object->config.get(), keys, true);
            if (no_tower_exclusion_conflict(effective, true, count))
                return true;
        }
    }
    return false;
}

static bool config_has_enabled_prime_tower(const DynamicPrintConfig& config)
{
    return !config.has("enable_prime_tower") || config.opt_bool("enable_prime_tower");
}

static bool config_allows_flush_into_skeleton(const DynamicPrintConfig& config)
{
    return flush_option_availability(config, current_printer_in_plate_toolchange()).skeleton;
}

static bool has_any_flush_into_skeleton_enabled(bool current_enabled)
{
    if (current_enabled)
        return true;

    if (wxGetApp().preset_bundle != nullptr) {
        const DynamicPrintConfig& print_config = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        const ConfigOption* print_option = print_config.option("flush_into_skeleton");
        if (print_option != nullptr && print_option->getBool())
            return true;
    }

    if (wxGetApp().plater() != nullptr) {
        for (const auto* object : wxGetApp().model().objects) {
            const ConfigOption* object_option = object != nullptr ? object->config.option("flush_into_skeleton") : nullptr;
            if (object_option != nullptr && object_option->getBool())
                return true;
        }
    }

    return false;
}

static void sync_multicolor_method_to_flush_into_skeleton(bool enabled, bool force_enabled = false)
{
    if (wxGetApp().preset_bundle == nullptr)
        return;

    const auto& process = wxGetApp().preset_bundle->prints.get_edited_preset().config;
    const bool tower = config_has_enabled_prime_tower(process);
    const bool in_plate = current_printer_in_plate_toolchange();
    const bool target_enabled = no_tower_flush_capability(tower, in_plate) || force_enabled ||
        (with_tower_skeleton_capability(tower, in_plate) && has_any_flush_into_skeleton_enabled(enabled));
    DynamicPrintConfig& printer_config = wxGetApp().preset_bundle->printers.get_edited_preset().config;
    ConfigOptionBool* multicolor_method = printer_config.option<ConfigOptionBool>("multicolor_method");
    if (multicolor_method == nullptr || multicolor_method->value == target_enabled)
        return;

    printer_config.set_key_value("multicolor_method", new ConfigOptionBool(target_enabled));
    if (Tab* printer_tab = wxGetApp().get_tab(Preset::TYPE_PRINTER)) {
        printer_tab->update_dirty();
        printer_tab->reload_config();
    }
}

void Tab::on_value_change(const std::string& opt_key, const boost::any& value)
{
    if (wxGetApp().plater() == nullptr) {
        return;
    }

    if (opt_key == "machine_is_belt")
        update_support_options_visibility();

    const bool is_fff = supports_printer_technology(ptFFF);
    ConfigOptionsGroup* og_freq_chng_params = wxGetApp().sidebar().og_freq_chng_params(is_fff);

    if (Test::enable_test)
        return;

    const bool no_tower_model_edit = (opt_key == "flush_into_infill" || opt_key == "flush_into_skeleton") &&
        use_no_tower_model_defaults(*m_config, current_printer_in_plate_toolchange());
    if (no_tower_model_edit) {
        try {
            const bool enabled = boost::any_cast<bool>(value);
            if (!apply_no_tower_model_change_to_objects(opt_key, enabled)) {
                DynamicPrintConfig new_conf = *m_config;
                apply_no_tower_model_user_change(new_conf, new_conf, opt_key, enabled,
                                                prime_tower_system_config(m_preset_bundle->prints));
                m_config_manipulation.apply(m_config, &new_conf);
            }
            sync_multicolor_method_to_flush_into_skeleton(m_config->opt_bool("flush_into_skeleton"), true);
        } catch (...) {
        }
    }

    if (!no_tower_model_edit && opt_key == "flush_into_skeleton") {
        try {
            const bool requested_enabled = boost::any_cast<bool>(value);
            DynamicPrintConfig new_conf = *m_config;
            const bool tower = config_has_enabled_prime_tower(new_conf);
            const bool in_plate = current_printer_in_plate_toolchange();
            const bool can_enable = requested_enabled &&
                (with_tower_skeleton_capability(tower, in_plate) || no_tower_flush_capability(tower, in_plate));
            if (can_enable) {
                if (new_conf.has("flush_into_infill"))
                    new_conf.set_key_value("flush_into_infill", new ConfigOptionBool(false));
                if (new_conf.has("flush_into_objects"))
                    new_conf.set_key_value("flush_into_objects", new ConfigOptionBool(false));
            }
            const bool enabled = can_enable && config_allows_flush_into_skeleton(new_conf);
            new_conf.set_key_value("flush_into_skeleton", new ConfigOptionBool(enabled));
            apply_flush_into_skeleton_linked_options(new_conf,
                enabled || no_tower_model_structure_required(new_conf, current_printer_in_plate_toolchange()));
            m_config_manipulation.apply(m_config, &new_conf);
            sync_multicolor_method_to_flush_into_skeleton(enabled);
        } catch (...) {
        }
    }

    if (!no_tower_model_edit && (opt_key == "flush_into_objects" ||
        (opt_key == "flush_into_infill" && config_has_enabled_prime_tower(*m_config)))) {
        try {
            const bool enabled = boost::any_cast<bool>(value);
            if (enabled &&
                m_config->has("flush_into_skeleton") && m_config->opt_bool("flush_into_skeleton")) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("flush_into_skeleton", new ConfigOptionBool(false));
                apply_flush_into_skeleton_linked_options(new_conf,
                    no_tower_model_structure_required(new_conf, current_printer_in_plate_toolchange()));
                m_config_manipulation.apply(m_config, &new_conf);
                sync_multicolor_method_to_flush_into_skeleton(false);
            }
        } catch (...) {
        }
    }
    //BBS: GUI refactor
    if (og_freq_chng_params) {
        if (opt_key == "sparse_infill_density" || opt_key == "pad_enable")
        {
            boost::any val = og_freq_chng_params->get_config_value(*m_config, opt_key);
            og_freq_chng_params->set_value(opt_key, val);
        }

        if (opt_key == "pad_around_object") {
            for (PageShp& pg : m_pages) {
                Field* fld = pg->get_field(opt_key); /// !!! ysFIXME ????
                if (fld) fld->set_value(value, false);
            }
        }

        if (is_fff ?
            (opt_key == "enable_support" || opt_key == "support_type" || opt_key == "support_on_build_plate_only") :
            (opt_key == "supports_enable" || opt_key == "support_buildplate_only"))
            og_freq_chng_params->set_value("support", support_combo_value_for_config(*m_config, is_fff));

        if (!is_fff && (opt_key == "pad_enable" || opt_key == "pad_around_object"))
            og_freq_chng_params->set_value("pad", pad_combo_value_for_config(*m_config));

        if (opt_key == "brim_width")
        {
            bool val = m_config->opt_float("brim_width") > 0.0 ? true : false;
            og_freq_chng_params->set_value("brim", val);
        }
    }

    // Preserve automatic support selection; Print::validate checks the used nozzle diameters.

	
	//add test
    if (opt_key == "pellet_flow_coefficient") 
    {
        double double_value = Preset::convert_pellet_flow_to_filament_diameter(boost::any_cast<double>(value));
        m_config->set_key_value("filament_diameter", new ConfigOptionFloats{double_value});
	}

    if (opt_key == "filament_diameter") {
        double double_value = Preset::convert_filament_diameter_to_pellet_flow(boost::any_cast<double>(value));
        m_config->set_key_value("pellet_flow_coefficient", new ConfigOptionFloats{double_value});
    }
    
     if (opt_key == "enable_support") {
     /*   m_config->set_key_value("enable_support", new ConfigOptionBool{boost::any_cast<bool>(value)});
        bool check = m_config->opt_bool("enable_support");*/
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();
    }

    if (opt_key == "support_type") {
        int st_i = -1;
        try {
            st_i = boost::any_cast<int>(value);
        } catch (...) {
            return;
        }
        wxCommandEvent evt(EVT_SUPPORT_TYPE_CHANGED);
        evt.SetInt(st_i);
        wxPostEvent(wxGetApp().plater(), evt);
        DynamicPrintConfig new_conf = *m_config;
     /*   new_conf.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stNormal));
        m_config->opt_enum<SupportType>("support_type");*/
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();
    }

    if (opt_key == "single_extruder_multi_material") {
        const auto bSEMM = m_config->opt_bool("single_extruder_multi_material");
        wxGetApp().sidebar().show_SEMM_buttons(bSEMM);
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();
    }
    if (opt_key == "purge_in_prime_tower")
        wxGetApp().get_tab(Preset::TYPE_PRINT)->update();

    if (opt_key == "enable_prime_tower") {
        update_wiping_button_visibility();
        if (Tab* printer_tab = wxGetApp().get_tab(Preset::TYPE_PRINTER))
            printer_tab->update();
    }
    if (opt_key == "wipe_tower_rotation_angle") {
        DynamicConfig& global_cfg = wxGetApp().preset_bundle->project_config;
        if (global_cfg.has("wipe_tower_rotation_angle")) {
            global_cfg.set_key_value("wipe_tower_rotation_angle", new ConfigOptionFloat(boost::any_cast<double>(value)));
        }
    }

    if (opt_key == "prime_tower_width") {
        auto   plate_size   = wxGetApp().plater()->bed().build_volume().bounding_box().size();
        double max_width    = unscale_(std::max(plate_size(0), plate_size(1)));
        double double_value = boost::any_cast<double>(value);
        if (double_value > max_width) {
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value(opt_key, new ConfigOptionFloat(max_width));
            m_config_manipulation.apply(m_config, &new_conf);
        }
    }

    // reload scene to update timelapse wipe tower
    if (opt_key == "timelapse_type") {
        if (boost::any_cast<int>(value) == int(TimelapseType::tlSmooth) && m_config->opt_bool("wipe_tower_no_sparse_layers")) {
            MessageDialog dlg(wxGetApp().plater(),
                              _L("Smooth timelapse needs a prime tower on every layer, which is not compatible with \"No sparse layers\". \"No sparse layers\" has been turned off."),
                              _L("Warning"), wxICON_WARNING | wxOK);
            dlg.ShowModal();
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("wipe_tower_no_sparse_layers", new ConfigOptionBool(false));
            m_config_manipulation.apply(m_config, &new_conf);
        }
        wxGetApp().plater()->update();
    }

    if (opt_key == "wipe_tower_no_sparse_layers" && boost::any_cast<bool>(value) &&
        m_config->opt_enum<TimelapseType>("timelapse_type") == TimelapseType::tlSmooth) {
        MessageDialog dlg(wxGetApp().plater(),
                          _L("\"No sparse layers\" is not compatible with smooth timelapse, which needs a prime tower on every layer. Timelapse has been switched to traditional mode."),
                          _L("Warning"), wxICON_WARNING | wxOK);
        dlg.ShowModal();
        DynamicPrintConfig new_conf = *m_config;
        new_conf.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
        m_config_manipulation.apply(m_config, &new_conf);
        wxGetApp().plater()->update();
    }

    if (opt_key == "print_sequence" && m_config->opt_enum<PrintSequence>("print_sequence") == PrintSequence::ByObject) {
        auto printer_structure_opt = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<PrinterStructure>>("printer_structure");
        if (printer_structure_opt && printer_structure_opt->value == PrinterStructure::psI3) {
            wxString msg_text = _(L("Timelapse is not supported because Print sequence is set to \"By object\"."));
            msg_text += "\n\n" + _(L("Still print by object?"));

            MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
            auto          answer = dialog.ShowModal();
            if (answer == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
                m_config_manipulation.apply(m_config, &new_conf);
                wxGetApp().plater()->update();
            }
        }
    }

    if (opt_key == "enable_arc_fitting" || opt_key == "max_volumetric_extrusion_rate_slope" ||
        opt_key == "smooth_speed_discontinuity_area")
        m_config_manipulation.resolve_arc_fitting_smoothing_conflict(m_config, opt_key);

    // Creality:for appearance shortage
    // Mutual exclusion: accel recovery smoothing vs extrusion rate smoothing.
    // UI guard: apply the "last changed wins" rule.
    if (opt_key == "msao_recovery_enable") {
        bool enabled = false;
        try {
            enabled = boost::any_cast<bool>(value);
        } catch (...) {
            enabled = m_config->opt_bool(opt_key);
        }
        if (enabled) {
            const double slope = m_config->opt_float("max_volumetric_extrusion_rate_slope");
            if (slope != 0.0) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("max_volumetric_extrusion_rate_slope", new ConfigOptionFloat(0.0));
                m_config_manipulation.apply(m_config, &new_conf);
            }
        }
    } else if (opt_key == "max_volumetric_extrusion_rate_slope") {
        // Use the accepted configuration value after mutual exclusion.
        const double slope = m_config->opt_float(opt_key);
        if (slope != 0.0 && m_config->opt_bool("msao_recovery_enable")) {
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("msao_recovery_enable", new ConfigOptionBool(false));
            m_config_manipulation.apply(m_config, &new_conf);
        }
    }

    // BBS set support style to default when support type changes
    // Orca: do this only in simple mode
    if (opt_key == "support_type" && m_mode == comSimple) {
        DynamicPrintConfig new_conf = *m_config;
        new_conf.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(smsDefault));
        m_config_manipulation.apply(m_config, &new_conf);
    }

    // BBS popup a message to ask the user to set optimum parameters for tree support
    if (opt_key == "support_type" || opt_key == "support_style") {
        if (is_tree_slim(m_config->opt_enum<SupportType>("support_type"), m_config->opt_enum<SupportMaterialStyle>("support_style")) &&
            !(m_config->opt_float("support_top_z_distance") == 0 && m_config->opt_int("support_interface_top_layers") == 0 && m_config->opt_int("tree_support_wall_count_tree") == 2)) {
            wxString msg_text = _L("We have added an experimental style \"Tree Slim\" that features smaller support volume but weaker strength.\n"
                                    "We recommend using it with: 0 interface layers, 0 top distance, 2 walls.");
            msg_text += "\n\n" + _L("Change these settings automatically? \n"
                                    "Yes - Change these settings automatically\n"
                                    "No  - Do not change these settings for me");
            MessageDialog      dialog(wxGetApp().plater(), msg_text, "Suggestion", wxICON_WARNING | wxYES | wxNO);
            DynamicPrintConfig new_conf = *m_config;
            if (dialog.ShowModal() == wxID_YES) {
                new_conf.set_key_value("support_top_z_distance", new ConfigOptionFloat(0));
                new_conf.set_key_value("support_interface_top_layers", new ConfigOptionInt(0));
                new_conf.set_key_value("tree_support_wall_count_tree", new ConfigOptionInt(2));
                m_config_manipulation.apply(m_config, &new_conf);
            }
            wxGetApp().plater()->update();
        } else if ((m_config->opt_enum<SupportType>("support_type")==stTreeAuto && (m_config->opt_enum<SupportMaterialStyle>("support_style")==smsTreeStrong || m_config->opt_enum<SupportMaterialStyle>("support_style") == smsTreeHybrid)) &&
                   !((m_config->opt_float("support_top_z_distance") >=0.1 || is_support_filament(m_config->opt_int("support_interface_filament") - 1))
                       && m_config->opt_int("support_interface_top_layers") >1) ) {
            wxString msg_text = _L("For \"Tree Strong\" and \"Tree Hybrid\" styles, we recommend the following settings: at least 2 interface layers, at least 0.1mm top z distance or using support materials on interface.");
            msg_text += "\n\n" + _L("Change these settings automatically? \n"
                                    "Yes - Change these settings automatically\n"
                                    "No  - Do not change these settings for me");
            MessageDialog      dialog(wxGetApp().plater(), msg_text, "Suggestion", wxICON_WARNING | wxYES | wxNO);
            DynamicPrintConfig new_conf = *m_config;
            if (dialog.ShowModal() == wxID_YES) {
                if (!is_support_filament(m_config->opt_int("support_interface_filament") - 1) && m_config->opt_float("support_top_z_distance") < 0.1)
                    new_conf.set_key_value("support_top_z_distance", new ConfigOptionFloat(0.2));
                new_conf.set_key_value("support_interface_top_layers", new ConfigOptionInt(2));
                m_config_manipulation.apply(m_config, &new_conf);
            }
            wxGetApp().plater()->update();
        }
    }

    if (opt_key == "wall_sequence") {
        // Check whether \"adaptive outer wall/inner wall\" is selected

        if (m_config->opt_enum<WallSequence>("wall_sequence") == WallSequence::AdaptiveOuterInner) {
            // Then check whether overhang_speed_classic is enabled
            if (!(m_config->opt_bool("overhang_speed_classic") && m_config->opt_bool("enable_overhang_speed") &&
                 !m_config->opt_bool("slowdown_for_curled_perimeters"))) {
                wxString msg_text = _L("We have added an experimental wall sequence called \"adaptive outer wall/inner wall\" , which automatically switches the wall printing order when overhangs are detected.\n"
"We recommend using it together with \"Slow Down for Overhangs\" and \"Classic Mode\" enabled, and \"Slow Down for Curled Perimeters\" disabled.");
                msg_text += "\n\n" + _L("Change these settings automatically? \n"
                                        "Yes - Change these settings automatically\n"
                                        "No  - Do not change these settings for me");
                MessageDialog dialog(wxGetApp().plater(), msg_text, "Suggestion", wxICON_WARNING | wxYES | wxNO);
                DynamicPrintConfig new_conf = *m_config;
                if (dialog.ShowModal() == wxID_YES) {
                    new_conf.set_key_value("enable_overhang_speed", new ConfigOptionBoolsNullable{true});
                    new_conf.set_key_value("overhang_speed_classic", new ConfigOptionBool(true));
                    new_conf.set_key_value("slowdown_for_curled_perimeters", new ConfigOptionBool(false));
                    m_config_manipulation.apply(m_config, &new_conf);
                }
            }
        }
    }

    if (opt_key == "support_filament")
    {
        int filament_id = m_config->opt_int("support_filament") - 1; // the displayed id is based from 1, while internal id is based from 0
        int interface_filament_id = m_config->opt_int("support_interface_filament") - 1;
        auto& filament_presets = Slic3r::GUI::wxGetApp().preset_bundle->filament_presets;
        auto& filaments = Slic3r::GUI::wxGetApp().preset_bundle->filaments;
        bool            support_TPU = false;
        bool            petg_base = false;

        if (filament_id >= 0 && filament_id < filament_presets.size())
        {
            Slic3r::Preset* filament = filaments.find_preset(filament_presets[filament_id]);
            if (filament)
            {
                std::string filament_type = filament->config.option<ConfigOptionStrings>("filament_type")->values[0];
                support_TPU = filament_type == "PLA" && has_filaments({ "TPU", "TPU-AMS" });
                petg_base = is_regular_petg(filament->config, 1);
            }
        }

        const auto &applying = m_config_manipulation.applying_keys();
        const bool confirm_base = petg_base ?
            !m_postpone_update_ui && std::find(applying.begin(), applying.end(), opt_key) == applying.end() :
            is_support_filament(filament_id, false) && !is_soluble_filament(filament_id) && !has_filaments({ "TPU", "TPU-AMS" });
        if (confirm_base)
        {
            wxString msg_text = petg_base ? _L("This filament is not recommended for the support base. Do you want to use it anyway?") :
                _L("Non-soluble support materials are not recommended for support base. \n"
                "Are you sure to use them for support base? \n");
            MessageDialog      dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
            DynamicPrintConfig new_conf = *m_config;
            if (dialog.ShowModal() == wxID_NO)
            {
                new_conf.set_key_value("support_filament", new ConfigOptionInt(0));
                m_config_manipulation.apply(m_config, &new_conf);
                on_value_change(opt_key, 0);
                wxGetApp().plater()->update();
                return;
            }
            wxGetApp().plater()->update();
        }

        if ((is_soluble_filament(filament_id) || support_TPU) &&
            !(m_config->opt_float("support_top_z_distance") == 0 && m_config->opt_float("support_interface_spacing") == 0 &&
                m_config->opt_float("support_object_xy_distance") == 0 &&
                m_config->opt_enum<SupportMaterialInterfacePattern>("support_interface_pattern") == SupportMaterialInterfacePattern::smipRectilinearInterlaced &&
                filament_id == interface_filament_id)) {

            wxString msg_text;
            if (support_TPU)
            {
                msg_text = _L("When using PLA to support TPU, We recommend the following settings:\n"
                    "0 top z distance, 0 interface spacing, 0 support/object xy distance, interlaced rectilinear pattern, disable \n"
                    "independent support layer height and use PLA for both support interface and support base");
            }
            else
            {
                msg_text = _L("When using soluble material for the support, We recommend the following settings:\n"
                    "0 top z distance, 0 interface spacing, 0 support/object xy distance, interlaced rectilinear pattern, disable \n"
                    "independent support layer height and use soluble materials for both support interface and support base");
            }

            msg_text += "\n\n" + _L("Change these settings automatically? \n"
                "Yes - Change these settings automatically\n"
                "No  - Do not change these settings for me");

            MessageDialog      dialog(wxGetApp().plater(), msg_text, "Suggestion", wxICON_WARNING | wxYES | wxNO);
            DynamicPrintConfig new_conf = *m_config;
            if (dialog.ShowModal() == wxID_YES)
            {
                new_conf.set_key_value("support_top_z_distance", new ConfigOptionFloat(0));
                new_conf.set_key_value("support_interface_spacing", new ConfigOptionFloat(0));
                new_conf.set_key_value("support_object_xy_distance", new ConfigOptionFloat(0));
                new_conf.set_key_value("support_interface_pattern",
                    new ConfigOptionEnum<SupportMaterialInterfacePattern>(SupportMaterialInterfacePattern::smipRectilinearInterlaced));
                new_conf.set_key_value("independent_support_layer_height", new ConfigOptionBool(false));
                new_conf.set_key_value("support_interface_filament", new ConfigOptionInt(filament_id + 1));
                m_config_manipulation.apply(m_config, &new_conf);
            }
            wxGetApp().plater()->update();
        }
    }

    // BBS popup a message to ask the user to set optimum parameters for support interface if support materials are used
    if (opt_key == "support_interface_filament") {
        int filament_id = m_config->opt_int("support_filament") - 1;
        int interface_filament_id = m_config->opt_int("support_interface_filament") - 1; // the displayed id is based from 1, while internal id is based from 0
        auto& filament_presets = Slic3r::GUI::wxGetApp().preset_bundle->filament_presets;
        auto& filaments = Slic3r::GUI::wxGetApp().preset_bundle->filaments;


        bool            support_TPU = false;
        if (interface_filament_id >= 0 && interface_filament_id < filament_presets.size())
        {
            Slic3r::Preset* filament = filaments.find_preset(filament_presets[interface_filament_id]);
            if (filament)
            {
                std::string filament_type = filament->config.option<ConfigOptionStrings>("filament_type")->values[0];
                support_TPU = filament_type == "PLA" && has_filaments({ "TPU", "TPU-AMS" });
            }
        }

        bool is_support_filament_config = is_support_filament(interface_filament_id, false);

        bool is_parameters_set = m_config->opt_float("support_top_z_distance") == 0 && m_config->opt_float("support_interface_spacing") == 0 &&
            m_config->opt_enum<SupportMaterialInterfacePattern>("support_interface_pattern") == SupportMaterialInterfacePattern::smipRectilinearInterlaced;

        bool support_config = is_support_filament_config && !(is_parameters_set && (support_TPU ? m_config->opt_float("support_object_xy_distance") == 0 : -1));

        bool soluble_config = (is_soluble_filament(interface_filament_id) && !is_soluble_filament(filament_id));

        if (support_config || soluble_config)
        {
            wxString msg_text;
            if (support_TPU)
            {
                msg_text = _L("When using PLA to support TPU, We recommend the following settings:\n"
                    "0 top z distance, 0 interface spacing, 0 support/object xy distance, interlaced rectilinear pattern, disable \n"
                    "independent support layer height and use PLA for both support interface and support base");
            }
            else if (!is_soluble_filament(interface_filament_id))
            {
                msg_text = _L("When using support material for the support interface, We recommend the following settings:\n"
                              "0 top z distance, 0 interface spacing, concentric pattern and disable independent support layer height");
            }
            else
            {
                msg_text = _L("When using soluble material for the support interface, We recommend the following settings:\n"
                    "0 top z distance, 0 interface spacing, 0 support/object xy distance, interlaced rectilinear pattern, disable \n"
                    "independent support layer height and use soluble materials for both support interface and support base");
            }

            msg_text += "\n\n" + _L("Change these settings automatically? \n"
                "Yes - Change these settings automatically\n"
                "No  - Do not change these settings for me");
            MessageDialog      dialog(wxGetApp().plater(), msg_text, "Suggestion", wxICON_WARNING | wxYES | wxNO);
            DynamicPrintConfig new_conf = *m_config;
            if (dialog.ShowModal() == wxID_YES)
            {
                new_conf.set_key_value("support_top_z_distance", new ConfigOptionFloat(0));
                new_conf.set_key_value("support_interface_spacing", new ConfigOptionFloat(0));
                new_conf.set_key_value("support_interface_pattern",
                    new ConfigOptionEnum<SupportMaterialInterfacePattern>(SupportMaterialInterfacePattern::smipRectilinearInterlaced));
                new_conf.set_key_value("independent_support_layer_height", new ConfigOptionBool(false));

                if (support_TPU || (is_soluble_filament(interface_filament_id) && !is_soluble_filament(filament_id)))
                {
                    new_conf.set_key_value("support_object_xy_distance", new ConfigOptionFloat(0));
                    new_conf.set_key_value("support_filament", new ConfigOptionInt(interface_filament_id + 1));
                }
                m_config_manipulation.apply(m_config, &new_conf);
            }
            wxGetApp().plater()->update();
        }
    }

    if(opt_key == "make_overhang_printable"){
        if(m_config->opt_bool("make_overhang_printable")){
            wxString msg_text = _(
                L("Enabling this option will modify the model's shape. If your print requires precise dimensions or is part of an "
                  "assembly, it's important to double-check whether this change in geometry impacts the functionality of your print."));
            msg_text += "\n\n" + _(L("Are you sure you want to enable this option?"));
            MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
            dialog.SetButtonLabel(wxID_YES, _L("Enable"));
            dialog.SetButtonLabel(wxID_NO, _L("Cancel"));
            if (dialog.ShowModal() == wxID_NO) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("make_overhang_printable", new ConfigOptionBool(false));
                m_config_manipulation.apply(m_config, &new_conf);
                wxGetApp().plater()->update();
            }
        }
    }
    
    if(opt_key=="layer_height"){
        const auto full_config = wxGetApp().preset_bundle->full_config();
        const bool multi = is_multi_diameter_execution_candidate(full_config);
        const double base = multi ? primary_nozzle_diameter(full_config) : 0.;
        const auto &mins = full_config.option<ConfigOptionFloats>("min_layer_height")->values;
        const auto &maxs = full_config.option<ConfigOptionFloats>("max_layer_height")->values;
        const double layer_height_floor = multi ? multi_nozzle_min_layer_height(base, 0.) : *std::min_element(mins.begin(), mins.end());
        const double layer_height_ceil  = multi ? multi_nozzle_max_layer_height(base, 0.) : *std::max_element(maxs.begin(), maxs.end());
        const auto lh = m_config->opt_float("layer_height");
        const bool exceed_minimum_flag = lh < layer_height_floor - (multi ? EPSILON : 0.);
        const bool exceed_maximum_flag = lh > layer_height_ceil + (multi ? EPSILON : 0.);

        // ConfigManipulation resets excessive heights on update. Do not offer Ignore first.
        const bool will_reset = multi ? lh > base + EPSILON :
            layer_height_ceil > 0.2 && lh > layer_height_ceil + EPSILON && has_nozzle_type_parameters(full_config);
        if (!will_reset && (exceed_maximum_flag || exceed_minimum_flag)) {
            if (lh < EPSILON) {
                auto          msg_text = _(L("Layer height is too small.\nIt will set to min_layer_height\n"));
                MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxOK);
                dialog.SetButtonLabel(wxID_OK, _L("OK"));
                dialog.ShowModal();
                auto new_conf = *m_config;
                new_conf.set_key_value("layer_height", new ConfigOptionFloat(layer_height_floor));
                m_config_manipulation.apply(m_config, &new_conf);
            } else {
                const double recommended = exceed_maximum_flag ? layer_height_ceil : layer_height_floor;
                wxString msg_text;
                if (multi) {
                    msg_text = wxString::Format(
                        _L("The layer height of %.5g mm is outside the recommended range for multi-diameter printing (%.2f to %.2f mm).\n\n"
                           "The slicer may adjust the layer height for some nozzles. This can increase print time or affect print quality.\n\n"
                           "Adjust to the recommended range?"),
                        lh, layer_height_floor, layer_height_ceil);
                } else {
                    msg_text = _(L("Layer height exceeds the limit in Printer Settings -> Extruder -> Layer height limits ,this may "
                                   "cause printing quality issues."));
                    msg_text += "\n\n" + _(L("Adjust to the set range automatically? \n"));
                }
                MessageDialog dialog(wxGetApp().plater(), msg_text, "", wxICON_WARNING | wxYES | wxNO);
                dialog.SetButtonLabel(wxID_YES, multi ? wxString::Format(_L("Adjust to %.2f mm"), recommended) : _L("Adjust"));
                dialog.SetButtonLabel(wxID_NO, multi ? _L("Keep current setting") : _L("Ignore"));
                if (multi)
                    dialog.Fit();
                if (dialog.ShowModal() == wxID_YES) {
                    auto new_conf = *m_config;
                    new_conf.set_key_value("layer_height", new ConfigOptionFloat(recommended));
                    m_config_manipulation.apply(m_config, &new_conf);
                }
            }
            wxGetApp().plater()->update();
        }
    }

    // Paint penetration may not reach the sparse infill. Checked after the layer_height block above
    // so that a corrected layer height is used to resolve the shell thickness into layers.
    if (!m_postpone_update_ui && !is_nozzle_type_auto_field("top_color_penetration_layers") &&
        (opt_key == "top_color_penetration_layers" || opt_key == "bottom_color_penetration_layers" ||
         opt_key == "top_shell_layers" || opt_key == "bottom_shell_layers" ||
         opt_key == "top_shell_thickness" || opt_key == "bottom_shell_thickness" ||
         opt_key == "layer_height"))
        m_config_manipulation.check_color_penetration_layers(m_config, opt_key);

    if (opt_key == "overhang_optimization")
    {
        
        if (m_config->opt_bool("overhang_optimization"))
        {
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("overhang_optimization", new ConfigOptionBool(true));
            m_config_manipulation.apply(m_config, &new_conf);
            wxGetApp().plater()->update();
        }
        else
        {
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("overhang_optimization", new ConfigOptionBool(false));
            m_config_manipulation.apply(m_config, &new_conf);
            wxGetApp().plater()->update();
        }
    }

    // -1 means caculate all
    auto update_flush_volume = [](int idx = -1) {
        if (idx < 0) {
            const size_t filament_size =
                wxGetApp().preset_bundle != nullptr ?
                    wxGetApp().preset_bundle->filament_presets.size() : 0;
            for (size_t i = 0; i < filament_size; ++i)
                wxGetApp().plater()->sidebar().auto_calc_flushing_volumes(i);
        }
        else
            wxGetApp().plater()->sidebar().auto_calc_flushing_volumes(idx);
        };


    string opt_key_without_idx = opt_key.substr(0, opt_key.find('#'));

    if (opt_key_without_idx == "long_retractions_when_cut") {
        unsigned char activate = boost::any_cast<unsigned char>(value);
        if (activate == 1) {
            MessageDialog dialog(wxGetApp().plater(),
                _L("Experimental feature: Retracting and cutting off the filament at a greater distance during filament changes to minimize flush."
                    "Although it can notably reduce flush,  it may also elevate the risk of nozzle clogs or other printing complications."), "", wxICON_WARNING | wxOK);
            dialog.ShowModal();
        }
    }

    if (opt_key == "filament_long_retractions_when_cut"){
        unsigned char activate = boost::any_cast<unsigned char>(value);
        if (activate == 1) {
            MessageDialog dialog(wxGetApp().plater(), 
            _L("Experimental feature: Retracting and cutting off the filament at a greater distance during filament changes to minimize flush."
            "Although it can notably reduce flush, it may also elevate the risk of nozzle clogs or other printing complications.Please use with the latest printer firmware."), "", wxICON_WARNING | wxOK);
            dialog.ShowModal();
        }
    }

    // Keep Mixed Filaments global settings in sync with project_config
    if (m_type == Preset::TYPE_PRINT &&
        (opt_key == "mixed_color_layer_height_a" ||
         opt_key == "mixed_color_layer_height_b" ||
         opt_key == "mixed_filament_gradient_mode" ||
         opt_key == "mixed_filament_height_lower_bound" ||
         opt_key == "mixed_filament_height_upper_bound" ||
         opt_key == "mixed_filament_advanced_dithering" ||
         opt_key == "mixed_filament_pointillism_pixel_size" ||
         opt_key == "mixed_filament_pointillism_line_gap" ||
         opt_key == "mixed_filament_surface_indentation" ||
         opt_key == "dithering_z_step_size" ||
         opt_key == "dithering_local_z_mode" ||
         opt_key == "dithering_step_painted_zones_only" ||
         opt_key == "mixed_filament_definitions")) {
        DynamicPrintConfig &project_cfg = wxGetApp().preset_bundle->project_config;
        if (const ConfigOption *opt = m_config->option(opt_key))
            project_cfg.set_key_value(opt_key, opt->clone());
    }

    if (m_postpone_update_ui) {
        // It means that not all values are rolled to the system/last saved values jet.
        // And call of the update() can causes a redundant check of the config values,
        return;
    }

    update();
    if(m_active_page)
        m_active_page->update_visibility(m_mode, true);
    m_page_view->GetParent()->Layout();
}

void Tab::show_timelapse_warning_dialog() {
    if (!m_is_timelapse_wipe_tower_already_prompted) {
        wxString      msg_text = _(L("When recording timelapse without toolhead, it is recommended to add a \"Timelapse Wipe Tower\" \n"
                                "by right-click the empty position of build plate and choose \"Add Primitive\"->\"Timelapse Wipe Tower\"."));
        msg_text += "\n";
        MessageDialog dialog(nullptr, msg_text, "", wxICON_WARNING | wxOK);
        dialog.ShowModal();
        m_is_timelapse_wipe_tower_already_prompted = true;
    }
}

// Show/hide the 'purging volumes' button
void Tab::update_wiping_button_visibility() {
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return; // ys_FIXME
		
	//add test
    // Orca: it's not used
    //
    // bool wipe_tower_enabled = dynamic_cast<ConfigOptionBool*>(  (m_preset_bundle->prints.get_edited_preset().config  ).option("enable_prime_tower"))->value;
    // bool multiple_extruders = dynamic_cast<ConfigOptionFloats*>((m_preset_bundle->printers.get_edited_preset().config).option("nozzle_diameter"))->values.size() > 1;
    // auto wiping_dialog_button = wxGetApp().sidebar().get_wiping_dialog_button();
    // if (wiping_dialog_button) {
    //     wiping_dialog_button->Show(wipe_tower_enabled && multiple_extruders);
    //     wiping_dialog_button->GetParent()->Layout();
    // }

}

// Tabs share the page view. Release its fields while the previous tab still
// owns the view, before the incoming tab can destroy the old controls.
static void clear_previous_tab(ParamsPanel* panel, Tab* next)
{
    auto* previous = dynamic_cast<Tab*>(panel->get_current_tab());
    if (!previous || previous == next)
        return;

    previous->clear_pages();
    previous->unselect_tree_item();
}

void Tab::activate_option(const std::string& option_id, const wxString& category)
{
    // Search indexes point vectors by slot. The shared offset editor has no slot binding.
    const bool shared_offset = m_type == Preset::TYPE_PRINTER && option_id.rfind("extruder_offset#", 0) == 0 &&
                               m_config && printer_uses_shared_extruder_page(*m_config);
    const std::string opt_key = shared_offset ? "extruder_offset" : option_id;
    wxString page_title = translate_category(category, m_type);

    auto cur_item = m_tabctrl->GetFirstVisibleItem();
    if (cur_item < 0)
        return;

    if (m_type == Preset::TYPE_PRINTER || m_type == Preset::TYPE_FILAMENT) {
        // A direct jump changes the active tab before SelectItem dispatches the page change.
        clear_previous_tab(m_parent, this);
        m_parent->set_active_tab(this);
        m_parent->OnPanelShowInit();
    }
    wxGetApp().mainframe->select_tab((wxPanel*)m_parent);

    while (cur_item >= 0) {
        if (page_title.empty()) {
            bool has = false;
            for (auto &g : m_pages[cur_item]->m_optgroups) {
                for (auto &l : g->get_lines()) {
                    for (auto &o : l.get_options()) { if (o.opt.opt_key == opt_key) { has = true; break; } }
                    if (has) break;
                }
                if (has) break;
            }
            if (!has) {
                cur_item = m_tabctrl->GetNextVisible(cur_item);
                continue;
            }
        } else {
            auto title = m_tabctrl->GetItemText(cur_item);
            if (page_title != title) {
                cur_item = m_tabctrl->GetNextVisible(cur_item);
                continue;
            }
        }

        m_tabctrl->SelectItem(cur_item);
        break;
    }

    auto set_focus = [](wxWindow* win) {
        win->SetFocus();
#ifdef WIN32
        if (wxTextCtrl* text = dynamic_cast<wxTextCtrl*>(win))
            text->SetSelection(-1, -1);
        else if (wxSpinCtrl* spin = dynamic_cast<wxSpinCtrl*>(win))
            spin->SetSelection(-1, -1);
#endif // WIN32
    };

    Field* field = get_field(opt_key);

    // focused selected field
    if (field) {
        set_focus(field->getWindow());
        if (!field->getWindow()->HasFocus()) {
            wxScrollEvent evt(wxEVT_SCROLL_CHANGED);
            evt.SetEventObject(field->getWindow());
            wxPostEvent(m_page_view, evt);
        }
    }
    else if (category == "Single extruder MM setup") {
       // When we show and hide "Single extruder MM setup" page,
       // related options are still in the search list
       // So, let's hightlighte a "single_extruder_multi_material" option,
       // as a "way" to show hidden page again
       field = get_field("single_extruder_multi_material");
       if (field)
           set_focus(field->getWindow());
    }

    if (opt_key == "before_layer_change_gcode" && m_active_page) {
        for (const auto& opt_group : m_active_page->m_optgroups) {
            if (Field* title_field = opt_group->get_fieldc(opt_key, -1); title_field && opt_group->stb) {
                m_highlighter.init(opt_group->stb, title_field->get_blink_ptr(), true);
                return;
            }
        }
    }

    m_highlighter.init(get_custom_ctrl_with_blinking_ptr(opt_key));
}

void Tab::apply_searcher()
{
    wxGetApp().sidebar().get_searcher().apply(m_config, m_type, m_mode);
}

// Explicit preset copies use this cache. Printer switches collect dependent edits locally
// and apply them together through PresetBundle::apply_printer_switch_edits().
static const ConfigOptionStrings* transfer_row_names(const DynamicPrintConfig& config, NozzleParameterTable table)
{
    const char* legacy_key = table == NozzleParameterTable::Process ? "print_extruder_variant" : "filament_extruder_variant";
    return config.option<ConfigOptionStrings>(has_nozzle_type_parameters(config) ? nozzle_type_parameter_key(table) : legacy_key);
}

static bool remap_transfer_rows(ConfigOptionVectorBase& destination, const ConfigOptionVectorBase& source,
                                const ConfigOptionStrings* from, const ConfigOptionStrings* to, int selected_row,
                                int master_extruder)
{
    if (!from || !to || from->empty() || to->empty() ||
        (source.size() != 1 && source.size() != from->size()) ||
        (destination.size() != 1 && destination.size() != to->size()) ||
        (selected_row >= 0 && size_t(selected_row) >= from->size()))
        return false;

    bool complete = true;
    for (size_t row = 0; row < from->size(); ++row) {
        if (selected_row >= 0 && row != size_t(selected_row))
            continue;
        const auto& name = from->values[row];
        // Prefer the master extruder if several legacy slots share a type.
        if (selected_row < 0 && master_extruder > 0 && size_t(master_extruder) <= from->size() &&
            from->values[master_extruder - 1] == name && row != size_t(master_extruder - 1))
            continue;
        bool matched = false;
        for (size_t slot = 0; slot < to->size(); ++slot) {
            if (name.empty() || to->values[slot] != name)
                continue;
            // Expand a common default before changing just one of the target rows.
            if (destination.size() == 1 && to->size() > 1)
                destination.resize(to->size());
            destination.set_at(&source, slot, source.size() == 1 ? 0 : row);
            matched = true;
        }
        complete &= matched;
    }
    return complete;
}

static bool collect_cross_layout_changes(DynamicPrintConfig& changes, const DynamicPrintConfig& target,
                                         const SharedNozzleTransferState& transfer, NozzleParameterTable table)
{
    const auto* from = transfer_row_names(transfer.source, table);
    const auto* to = transfer_row_names(target, table);
    const auto* master = transfer.printer.option<ConfigOptionInt>("master_extruder_id");
    bool complete = true;
    for (const auto& token : transfer.options) {
        const auto [key, row] = split_process_variant_option_id(token);
        const auto storage = nozzle_type_parameter_storage(table, key);
        const ConfigOption* source = transfer.source.option(key);
        const ConfigOption* destination = target.option(key);
        if (!source || !destination || source->type() != destination->type() ||
            storage == NozzleTypeParameterStorage::Identity || storage == NozzleTypeParameterStorage::ProjectState) {
            complete = false;
            continue;
        }
        const auto* original = dynamic_cast<const ConfigOptionVectorBase*>(source);
        if (storage == NozzleTypeParameterStorage::Type) {
            if (!changes.has(key))
                changes.set_key_value(key, destination->clone());
            auto* values = dynamic_cast<ConfigOptionVectorBase*>(changes.option(key));
            if (!values || !original || !remap_transfer_rows(*values, *original, from, to, row, master ? master->value : 1))
                complete = false;
        } else if (storage == NozzleTypeParameterStorage::Common && original && original->size() != 1) {
            complete = false;
        } else if (row >= 0) {
            if (!changes.has(key))
                changes.set_key_value(key, destination->clone());
            auto* values = dynamic_cast<ConfigOptionVectorBase*>(changes.option(key));
            if (original && values && size_t(row) < original->size() && size_t(row) < values->size())
                values->set_at(original, row, row);
            else
                complete = false;
        } else {
            changes.set_key_value(key, source->clone());
        }
    }
    // The user already chose ZAA. Carry its paired setting before the target
    // preset is validated, even if arc fitting was off by default in the source.
    const auto* zaa = changes.option<ConfigOptionBool>("zaa_enabled");
    const auto* arc = transfer.source.option<ConfigOptionBool>("enable_arc_fitting");
    if (table == NozzleParameterTable::Process && zaa && zaa->value && arc && !arc->value)
        changes.set_key_value("enable_arc_fitting", arc->clone());
    return complete;
}

void Tab::cache_config_diff(const std::vector<std::string>& selected_options, const DynamicPrintConfig* config,
                            const DynamicPrintConfig* source_printer)
{
    const auto& source = config ? *config : m_presets->get_edited_preset().config;
    m_cached_type_parameter_layout = has_nozzle_type_parameters(source);
    m_cache_config.clear();
    if (m_type == Preset::TYPE_PRINT || m_type == Preset::TYPE_FILAMENT ||
        (m_type == Preset::TYPE_PRINTER && *m_cached_type_parameter_layout)) {
        SharedNozzleTransferState state;
        state.source = source;
        state.printer = m_type == Preset::TYPE_PRINTER ? source :
            source_printer ? *source_printer : m_preset_bundle->printers.get_edited_preset().config;
        state.options = selected_options;
        shared_nozzle_transfer_states()[this] = std::move(state);
    } else {
        shared_nozzle_transfer_states().erase(this);
        m_cache_config.apply_only(source, selected_options);
    }
}

void Tab::apply_config_from_cache()
{
    bool was_applied = false;
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": enter");
    auto shared_cache = shared_nozzle_transfer_states().find(this);
    const auto& edited = m_presets->get_edited_preset().config;
    const bool cross_layout = m_cached_type_parameter_layout &&
        *m_cached_type_parameter_layout != has_nozzle_type_parameters(edited);
    bool skipped = false;
    if (shared_cache != shared_nozzle_transfer_states().end() && m_type != Preset::TYPE_PRINTER &&
        (cross_layout || !m_cached_type_parameter_layout.value_or(false))) {
        const auto& transfer = shared_cache->second;
        if (cross_layout) {
            const auto table = m_type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
            skipped = !collect_cross_layout_changes(m_cache_config, edited, transfer, table);
        } else {
            m_cache_config.apply_only(transfer.source, transfer.options);
        }
        shared_nozzle_transfer_states().erase(shared_cache);
        shared_cache = shared_nozzle_transfer_states().end();
    } else if (cross_layout) {
        MessageDialog dialog(m_parent, _L("Cannot transfer nozzle parameters between different configuration formats."),
                             _L("Error"), wxOK | wxICON_ERROR);
        dialog.ShowModal();
        return;
    }
    // A shared transfer includes nozzle count and project selection in its rollback.
    if (m_type == Preset::TYPE_PRINTER && shared_cache == shared_nozzle_transfer_states().end())
        was_applied = static_cast<TabPrinter*>(this)->apply_extruder_cnt_from_cache();

    if (shared_cache != shared_nozzle_transfer_states().end()) {
        auto& target = m_presets->get_edited_preset().config;
        const auto& printer = m_type == Preset::TYPE_PRINTER ? target : m_preset_bundle->printers.get_edited_preset().config;
        const NozzleParameterTable table = m_type == Preset::TYPE_PRINTER ? NozzleParameterTable::Printer :
            m_type == Preset::TYPE_PRINT ? NozzleParameterTable::Process : NozzleParameterTable::Filament;
        const DynamicPrintConfig previous_target = target;
        const DynamicPrintConfig previous_project = m_preset_bundle->project_config;
        const bool tower_changed = std::find(shared_cache->second.options.begin(), shared_cache->second.options.end(),
                                            "prime_tower_width") != shared_cache->second.options.end();
        try {
            if (m_type == Preset::TYPE_PRINTER)
                was_applied = static_cast<TabPrinter*>(this)->apply_extruder_cnt_from_cache();
            copy_nozzle_parameter_options(target, printer, shared_cache->second.source,
                shared_cache->second.printer, table, shared_cache->second.options);
        } catch (const ConfigurationError& error) {
            target.apply(previous_target);
            m_preset_bundle->project_config.apply(previous_project);
            if (was_applied && m_type == Preset::TYPE_PRINTER)
                static_cast<TabPrinter*>(this)->cache_extruder_cnt(&shared_cache->second.source);
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << error.what();
            MessageDialog dialog(m_parent, wxString::FromUTF8(error.what()), _L("Error"), wxOK | wxICON_ERROR);
            dialog.ShowModal();
            // Retain the source snapshot so a failed transfer never loses the edits.
            return;
        }
        shared_nozzle_transfer_states().erase(shared_cache);
        if (tower_changed)
            on_value_change("prime_tower_width", target.option<ConfigOptionFloat>("prime_tower_width")->value);
        was_applied = true;
    }
    m_cached_type_parameter_layout.reset();
    if (!m_cache_config.empty()) {
        // Vendor capability comes from the selected target printer.
        m_cache_config.erase("prime_tower_toolchange_at_start");
        m_presets->get_edited_preset().config.apply(m_cache_config);
        ConfigOption* opt = m_cache_config.option("prime_tower_width");
        if (opt) {
            on_value_change("prime_tower_width", dynamic_cast<const ConfigOptionFloat*>(opt)->value);
        }
        m_cache_config.clear();

        was_applied = true;
    }

    if (was_applied)
        update_dirty();
    if (skipped) {
        MessageDialog warning(m_parent,
            _L("When switching to a printer with a different extruder type or count, changes to extruder or multi-nozzle related settings will be discarded or reset."),
            _L("Warning"), wxOK | wxICON_WARNING);
        warning.ShowModal();
    }
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": exit, was_applied=%1%")%was_applied;
}

// Call a callback to update the selection of presets on the plater:
// To update the content of the selection boxes,
// to update the filament colors of the selection boxes,
// to update the "dirty" flags of the selection boxes,
// to update number of "filament" selection boxes when the number of extruders change.
void Tab::on_presets_changed()
{
    if (wxGetApp().plater() == nullptr)
        return;

    // Instead of PostEvent (EVT_TAB_PRESETS_CHANGED) just call update_presets
    wxGetApp().plater()->sidebar().update_presets(m_type);
    auto vtp = wxGetApp().preset_bundle->get_current_vendor_type();
    wxGetApp().plater()->get_partplate_list().set_verder_type(vtp);


    // Printer selected at the Printer tab, update "compatible" marks at the print and filament selectors.
    for (auto t: m_dependent_tabs)
    {
        Tab* tab = wxGetApp().get_tab(t);
        // If the printer tells us that the print or filament/sla_material preset has been switched or invalidated,
        // refresh the print or filament/sla_material tab page.
        // But if there are options, moved from the previously selected preset, update them to edited preset
        tab->apply_config_from_cache();
        tab->load_current_preset(m_type);
    }
    // clear m_dependent_tabs after first update from select_preset()
    // to avoid needless preset loading from update() function
    m_dependent_tabs.clear();

    wxGetApp().plater()->update_project_dirty_from_presets();
}

void Tab::build_preset_description_line(ConfigOptionsGroup* optgroup)
{
    auto description_line = [this](wxWindow* parent) {
        return description_line_widget(parent, &m_parent_preset_description_line);
    };

    auto detach_preset_btn = [this](wxWindow* parent) {
        m_detach_preset_btn = new ScalableButton(parent, wxID_ANY, "lock_normal_sys", "",
                                                 wxDefaultSize, wxDefaultPosition, wxBU_LEFT | wxBU_EXACTFIT, true);
        ScalableButton* btn = m_detach_preset_btn;
        btn->SetFont(Slic3r::GUI::wxGetApp().normal_font());

        auto sizer = new wxBoxSizer(wxHORIZONTAL);
        sizer->Add(btn);

        //btn->Bind(wxEVT_BUTTON, [this, parent](wxCommandEvent&)
        //{
        //	bool system = m_presets->get_edited_preset().is_system;
        //	bool dirty  = m_presets->get_edited_preset().is_dirty;
        //    wxString msg_text = system ?
        //    	_(L("A copy of the current system preset will be created, which will be detached from the system preset.")) :
        //        _(L("The current custom preset will be detached from the parent system preset."));
        //    if (dirty) {
	       //     msg_text += "\n\n";
        //    	msg_text += _(L("Modifications to the current profile will be saved."));
        //    }
        //    msg_text += "\n\n";
        //    msg_text += _(L("This action is not revertible.\nDo you want to proceed?"));

        //    //wxMessageDialog dialog(parent, msg_text, _(L("Detach preset")), wxICON_WARNING | wxYES_NO | wxCANCEL);
        //    MessageDialog dialog(parent, msg_text, _(L("Detach preset")), wxICON_WARNING | wxYES_NO | wxCANCEL);
        //    if (dialog.ShowModal() == wxID_YES)
        //        save_preset(m_presets->get_edited_preset().is_system ? std::string() : m_presets->get_edited_preset().name, true);
        //});

        btn->Hide();

        return sizer;
    };

    Line line = Line{ "", "" };
    line.full_width = 1;

    line.append_widget(description_line);
    line.append_widget(detach_preset_btn);
    optgroup->append_line(line);
}

void Tab::update_preset_description_line()
{
    const Preset* parent = m_presets->get_selected_preset_parent();
    const Preset& preset = m_presets->get_edited_preset();

    wxString description_line;

    //if (preset.is_default) {
    //    description_line = _(L("This is a default preset."));
    //} else if (preset.is_system) {
    //    description_line = _(L("This is a system preset."));
    //} else if (parent == nullptr) {
    //    description_line = _(L("Current preset is inherited from the default preset."));
    //} else {
    //    std::string name = parent->name;
    //    boost::replace_all(name, "&", "&&");
    //    description_line = _(L("Current preset is inherited from")) + ":\n\t" + from_u8(name);
    //}

    //if (preset.is_default || preset.is_system)
    //    description_line += "\n\t" + _(L("It can't be deleted or modified.")) +
    //                        "\n\t" + _(L("Any modifications should be saved as a new preset inherited from this one.")) +
    //                        "\n\t" + _(L("To do that please specify a new name for the preset."));

    //if (parent && parent->vendor)
    //{
    //    description_line += "\n\n" + _(L("Additional information:")) + "\n";
    //    description_line += "\t" + _(L("vendor")) + ": " + (m_type == Slic3r::Preset::TYPE_PRINTER ? "\n\t\t" : "") + parent->vendor->name +
    //                        ", ver: " + parent->vendor->config_version.to_string();
    //    if (m_type == Slic3r::Preset::TYPE_PRINTER) {
    //        const std::string &printer_model = preset.config.opt_string("printer_model");
    //        if (! printer_model.empty())
    //            description_line += "\n\n\t" + _(L("printer model")) + ": \n\t\t" + printer_model;
    //        switch (preset.printer_technology()) {
    //        case ptFFF:
    //        {
    //            //FIXME add prefered_sla_material_profile for SLA
    //            const std::string              &default_print_profile = preset.config.opt_string("default_print_profile");
    //            const std::vector<std::string> &default_filament_profiles = preset.config.option<ConfigOptionStrings>("default_filament_profile")->values;
    //            if (!default_print_profile.empty())
    //                description_line += "\n\n\t" + _(L("default print profile")) + ": \n\t\t" + default_print_profile;
    //            if (!default_filament_profiles.empty())
    //            {
    //                description_line += "\n\n\t" + _(L("default filament profile")) + ": \n\t\t";
    //                for (auto& profile : default_filament_profiles) {
    //                    if (&profile != &*default_filament_profiles.begin())
    //                        description_line += ", ";
    //                    description_line += profile;
    //                }
    //            }
    //            break;
    //        }
    //        case ptSLA:
    //        {
    //            //FIXME add prefered_sla_material_profile for SLA
    //            const std::string &default_sla_material_profile = preset.config.opt_string("default_sla_material_profile");
    //            if (!default_sla_material_profile.empty())
    //                description_line += "\n\n\t" + _(L("default SLA material profile")) + ": \n\t\t" + default_sla_material_profile;

    //            const std::string &default_sla_print_profile = preset.config.opt_string("default_sla_print_profile");
    //            if (!default_sla_print_profile.empty())
    //                description_line += "\n\n\t" + _(L("default SLA print profile")) + ": \n\t\t" + default_sla_print_profile;
    //            break;
    //        }
    //        default: break;
    //        }
    //    }
    //    else if (!preset.alias.empty())
    //    {
    //        description_line += "\n\n\t" + _(L("full profile name"))     + ": \n\t\t" + preset.name;
    //        description_line += "\n\t"   + _(L("symbolic profile name")) + ": \n\t\t" + preset.alias;
    //    }
    //}

    m_parent_preset_description_line->SetText(description_line, false);

    if (m_detach_preset_btn)
        m_detach_preset_btn->Show(parent && parent->is_system && !preset.is_default);
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();
}

void Tab::update_frequently_changed_parameters()
{
    const bool is_fff = supports_printer_technology(ptFFF);
    auto og_freq_chng_params = wxGetApp().sidebar().og_freq_chng_params(is_fff);
    if (!og_freq_chng_params) return;

    og_freq_chng_params->set_value("support", support_combo_value_for_config(*m_config, is_fff));
    if (! is_fff)
        og_freq_chng_params->set_value("pad", pad_combo_value_for_config(*m_config));

    const std::string updated_value_key = is_fff ? "sparse_infill_density" : "pad_enable";

    const boost::any val = og_freq_chng_params->get_config_value(*m_config, updated_value_key);
    og_freq_chng_params->set_value(updated_value_key, val);

    if (is_fff)
    {
        og_freq_chng_params->set_value("brim", bool(m_config->opt_float("brim_width") > 0.0));
        update_wiping_button_visibility();
    }
}

//BBS: BBS new parameter list
static void attach_page_group(Page& page, ConfigOptionsGroup& group)
{
    page.vsizer()->Add(group.sizer, 0, wxEXPAND | (group.is_legend_line() ? (wxLEFT | wxTOP) : wxALL),
                       settings_process_group_inset_px);
}

void TabPrint::build()
{
    m_tabctrl->Hide();

#ifdef __WXMSW__
    if (is_sidebar_process_preset(*this, m_type)) {
        // Build at most one group per idle event, in page order. A click can
        // finish a partially built category through the normal activation path.
        Bind(wxEVT_IDLE, [this](wxIdleEvent& event) {
            event.Skip();
            if (!m_active_page || m_page_switch_running || m_mode != comAdvanced ||
                !m_parent->is_active_and_shown_tab(this) || !m_page_view->IsShownOnScreen() ||
                m_page_view->IsFrozen() || wxWindow::GetCapture())
                return;

            for (const auto& page : m_pages) {
                if (page.get() == m_active_page || !page->get_show())
                    continue;
                for (const auto& group : page->m_optgroups) {
                    if (group->is_activated())
                        continue;
                    LASTINPUTINFO input{sizeof(LASTINPUTINFO)};
                    if (::GetLastInputInfo(&input) && ::GetTickCount() - input.dwTime < 500)
                        return;

                    // New controls start at (0, 0) before Hide() takes effect.
                    // Keep them from painting over the visible group's icon.
                    HWND surface = m_page_view->GetHandle();
                    if (!::IsWindowVisible(surface))
                        return;
                    ::SendMessage(surface, WM_SETREDRAW, FALSE, 0);
                    ScopeGuard restore_redraw([surface] {
                        ::SendMessage(surface, WM_SETREDRAW, TRUE, 0);
                    });
                    if (group->activate()) {
                        group->Hide();
                        attach_page_group(*page, *group);
                        if (consume_pooled_window_dpi_mismatch())
                            group->msw_rescale();
                        if (group == page->m_optgroups.back())
                            update_settings_panel_backgrounds(m_page_view, false);
                    }
                    event.RequestMore();
                    return;
                }
            }
        });
    }
#endif

    if (m_presets == nullptr)
        m_presets = &m_preset_bundle->prints;
    load_initial_data();

    auto page = add_options_page(L("Quality"), "custom-gcode_quality"); // ORCA: icon only visible on placeholders
        auto optgroup = page->new_optgroup(L("Layer height"), L"param_layer_height");
        optgroup->append_single_option_line("layer_height");
        optgroup->append_single_option_line("initial_layer_print_height");
        // Mixed color sublayer switch (phase A): pure data-flow validation,
        // default off keeps the G-code bit-identical to pre-port.  Phase B/C
        // will gate the actual sublayer emission on this flag.
        optgroup->append_single_option_line("enable_mixed_color_sublayer");
        optgroup->append_single_option_line("mixed_color_min_sublayer_height");
        optgroup = page->new_optgroup(L("Line width"), L"param_line_width");
        optgroup->m_on_before_change = [this](const std::string& key, const boost::any& value) {
            return on_double_wall_color_parameter_change(key, value);
        };
        optgroup->m_on_before_reset = [this](const std::string& key, const DynamicPrintConfig& reference,
                                           const std::vector<std::pair<int, int>>& indices) {
            return on_double_wall_color_parameter_reset(key, reference, indices);
        };
        optgroup->append_single_option_line("line_width");
        optgroup->append_single_option_line("initial_layer_line_width");
        optgroup->append_single_option_line("outer_wall_line_width");
        optgroup->append_single_option_line("inner_wall_line_width");
        optgroup->append_single_option_line("top_surface_line_width");
        optgroup->append_single_option_line("sparse_infill_line_width");
        optgroup->append_single_option_line("internal_solid_infill_line_width");
        optgroup->append_single_option_line("support_line_width");

        optgroup = page->new_optgroup(L("Seam"), L"param_seam");
        optgroup->append_single_option_line("seam_position", "seam");
        optgroup->append_single_option_line("staggered_inner_seams", "seam");
        optgroup->append_single_option_line("seam_gap","seam");
        optgroup->append_single_option_line("seam_slope_type", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_conditional", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_angle_threshold", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_overhang_threshold", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_joint_speed", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_start_height", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_entire_loop", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_min_length", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_steps", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("scarf_joint_flow_ratio", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("seam_slope_inner_walls", "seam#scarf-joint-seam");
        optgroup->append_single_option_line("role_based_wipe_speed","seam");
        optgroup->append_single_option_line("wipe_speed", "seam");
        optgroup->append_single_option_line("wipe_on_loops","seam");
        optgroup->append_single_option_line("wipe_before_external_loop","seam");


        optgroup = page->new_optgroup(L("Precision"), L"param_precision");
        optgroup->append_single_option_line("slice_closing_radius");
        optgroup->append_single_option_line("resolution");
        optgroup->append_single_option_line("enable_arc_fitting", "acr-move");
        optgroup->append_single_option_line("xy_hole_compensation", "xy-hole-contour-compensation");
        optgroup->append_single_option_line("xy_contour_compensation", "xy-hole-contour-compensation");
        optgroup->append_single_option_line("elefant_foot_compensation");
        optgroup->append_single_option_line("elefant_foot_compensation_layers");
        optgroup->append_single_option_line("precise_outer_wall", "Precise-wall");
        optgroup->append_single_option_line("wall_wall_overlap");
        optgroup->append_single_option_line("hole_to_polyhole");
        optgroup->append_single_option_line("hole_to_polyhole_threshold");
        optgroup->append_single_option_line("hole_to_polyhole_twisted");
        optgroup->append_single_option_line("precise_z_height");

        optgroup = page->new_optgroup(L("Z contouring"), L"param_zaa");
        // Translate the existing help separately so its translations remain valid.
        auto zaa_enabled = optgroup->get_option("zaa_enabled");
        zaa_enabled.opt.tooltip = _u8L(zaa_enabled.opt.tooltip) + "\n\n" +
            _u8L("When printing without a prime tower, flushing into supports and skeletons is currently unavailable "
                 "for objects using Z-layer anti-aliasing. This may increase filament use and print time.");
        optgroup->append_single_option_line(zaa_enabled);
        optgroup->append_single_option_line("zaa_wall_lowering_min_slope");
        optgroup->append_single_option_line("zaa_slice_plane_offset");
        optgroup->append_single_option_line("zaa_lock_top_surface_fill_direction");

        optgroup = page->new_optgroup(L("Ironing"), L"param_ironing");
        optgroup->append_single_option_line("ironing_type", "parameter/ironing");
        optgroup->append_single_option_line("ironing_pattern");
        optgroup->append_single_option_line("ironing_speed");
        optgroup->append_single_option_line("ironing_flow");
        optgroup->append_single_option_line("ironing_spacing");
        optgroup->append_single_option_line("ironing_angle");

        optgroup = page->new_optgroup(L("Wall generator"), L"param_wall_generator");
        optgroup->append_single_option_line("wall_generator", "wall-generator");
        optgroup->append_single_option_line("wall_transition_angle");
        optgroup->append_single_option_line("wall_transition_filter_deviation");
        optgroup->append_single_option_line("wall_transition_length");
        optgroup->append_single_option_line("wall_distribution_count");
        optgroup->append_single_option_line("initial_layer_min_bead_width");
        optgroup->append_single_option_line("min_bead_width");
        optgroup->append_single_option_line("min_feature_size");
        optgroup->append_single_option_line("min_length_factor");

        optgroup = page->new_optgroup(L("Walls and surfaces"), L"param_wall_surface");
        optgroup->m_on_before_change = [this](const std::string& key, const boost::any& value) {
            return on_double_wall_color_parameter_change(key, value);
        };
        optgroup->m_on_before_reset = [this](const std::string& key, const DynamicPrintConfig& reference,
                                           const std::vector<std::pair<int, int>>& indices) {
            return on_double_wall_color_parameter_reset(key, reference, indices);
        };
        optgroup->append_single_option_line("wall_sequence");
        optgroup->append_single_option_line("is_infill_first");
        optgroup->append_single_option_line("wall_direction");
        optgroup->append_single_option_line("print_flow_ratio");
        optgroup->append_single_option_line("top_solid_infill_flow_ratio");
        optgroup->append_single_option_line("bottom_solid_infill_flow_ratio");
        optgroup->append_single_option_line("only_one_wall_top");
        optgroup->append_single_option_line("min_width_top_surface");
        optgroup->append_single_option_line("only_one_wall_first_layer");
        optgroup->append_single_option_line("reduce_crossing_wall");
        optgroup->append_single_option_line("max_travel_detour_distance");

        optgroup->append_single_option_line("small_area_infill_flow_compensation", "small-area-infill-flow-compensation");
        Option option = optgroup->get_option("small_area_infill_flow_compensation_model");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = -1;
        optgroup->append_single_option_line(option, "small-area-infill-flow-compensation");
        optgroup->append_single_option_line("z_direction_outwall_speed_continuous");

        optgroup = page->new_optgroup(L("Bridging"), L"param_bridge");
        optgroup->append_single_option_line("bridge_flow");
	    optgroup->append_single_option_line("internal_bridge_flow");
        optgroup->append_single_option_line("bridge_density");
        optgroup->append_single_option_line("thick_bridges");
        optgroup->append_single_option_line("thick_internal_bridges");
        optgroup->append_single_option_line("dont_filter_internal_bridges");
        optgroup->append_single_option_line("counterbore_hole_bridging","counterbore-hole-bridging");
    
        optgroup = page->new_optgroup(L("Overhangs"), L"param_overhang");
        optgroup->append_single_option_line("detect_overhang_wall");
        optgroup->append_single_option_line("make_overhang_printable");
        optgroup->append_single_option_line("make_overhang_printable_angle");
        optgroup->append_single_option_line("make_overhang_printable_hole_size");
        optgroup->append_single_option_line("extra_perimeters_on_overhangs");
        optgroup->append_single_option_line("overhang_reverse");
        optgroup->append_single_option_line("overhang_reverse_internal_only");
        optgroup->append_single_option_line("overhang_reverse_threshold");
        //yy
        optgroup->append_single_option_line("overhang_optimization");

    page = add_options_page(L("Strength"), "custom-gcode_strength"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Walls"), L"param_wall");
        optgroup->append_single_option_line("wall_loops");
        optgroup->append_single_option_line("embedding_wall_into_infill");
        optgroup->append_single_option_line("alternate_extra_wall");
        optgroup->append_single_option_line("detect_thin_wall");

        optgroup = page->new_optgroup(L("Top/bottom shells"), L"param_shell");
        optgroup->append_single_option_line("top_surface_pattern", "fill-patterns#Infill of the top surface and bottom surface");
        optgroup->append_single_option_line("top_shell_layers");
        optgroup->append_single_option_line("top_shell_thickness");
        optgroup->append_single_option_line("top_color_penetration_layers");
        optgroup->append_single_option_line("bottom_surface_pattern", "fill-patterns#Infill of the top surface and bottom surface");
        optgroup->append_single_option_line("bottom_shell_layers");
        optgroup->append_single_option_line("bottom_shell_thickness");
        optgroup->append_single_option_line("bottom_color_penetration_layers");
        optgroup->append_single_option_line("top_bottom_infill_wall_overlap");

        optgroup = page->new_optgroup(L("Infill"), L"param_infill");
        optgroup->append_single_option_line("sparse_infill_density");
        optgroup->append_single_option_line("tpms_start_infill_density");
        optgroup->append_single_option_line("tpms_end_infill_density");
        optgroup->append_single_option_line("tpms_gradual_direction");
        optgroup->append_single_option_line("interior_coefficient");
        optgroup->append_single_option_line("surface_coefficient");
        optgroup->append_single_option_line("cell_type");
        optgroup->append_single_option_line("ai_infill");
        optgroup->append_single_option_line("sparse_infill_pattern", "fill-patterns#infill types and their properties of sparse");
        optgroup->append_single_option_line("infill_anchor");
        optgroup->append_single_option_line("infill_anchor_max");
        optgroup->append_single_option_line("internal_solid_infill_pattern");
        optgroup->append_single_option_line("gap_fill_target");
        optgroup->append_single_option_line("filter_out_gap_fill");
        optgroup->append_single_option_line("infill_wall_overlap");
        optgroup->append_single_option_line("external_infill_margin");

        optgroup->append_single_option_line("fill_multiline", "strength_settings_infill##fill-multiline");        

        //optgroup->append_single_option_line("sparse_infill_rotate_template", "strength_settings_infill#rotation");
        optgroup->append_single_option_line("locked_skin_infill_pattern", "fill-patterns#infill types and their properties of sparse");
        optgroup->append_single_option_line("locked_skeleton_infill_pattern", "fill-patterns#infill types and their properties of sparse");

        optgroup->append_single_option_line("skin_infill_density", "strength_settings_infill#locked-zag");
        optgroup->append_single_option_line("skeleton_infill_density", "strength_settings_infill#locked-zag");
        optgroup->append_single_option_line("minimum_skeleton_infill_density", "strength_settings_infill#locked-zag");
        optgroup->append_single_option_line("infill_lock_depth", "strength_settings_infill#locked-zag");
        optgroup->append_single_option_line("skin_infill_depth", "strength_settings_infill#locked-zag");
        optgroup->append_single_option_line("skin_infill_line_width", "strength_settings_infill#locked-zag");
        optgroup->append_single_option_line("skeleton_infill_line_width", "strength_settings_infill#locked-zag");
        optgroup->append_single_option_line("skeleton_wipe_line_width", "strength_settings_infill#locked-zag");

        optgroup->append_single_option_line("infill_rotate_step");
        optgroup->append_single_option_line("symmetric_infill_y_axis", "strength_settings_infill#zig-zag");
        optgroup->append_single_option_line("infill_shift_step", "strength_settings_infill#cross-hatch");

        optgroup->append_single_option_line("lateral_lattice_angle_1", "strength_settings_infill#2d-lattice");
        optgroup->append_single_option_line("lateral_lattice_angle_2", "strength_settings_infill#2d-lattice");
        optgroup->append_single_option_line("infill_overhang_angle", "strength_settings_infill#2d-honeycomb");



        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced");
        optgroup->append_single_option_line("infill_direction");
        optgroup->append_single_option_line("solid_infill_direction");
        optgroup->append_single_option_line("rotate_solid_infill_direction");
        optgroup->append_single_option_line("bridge_angle");
        optgroup->append_single_option_line("minimum_sparse_infill_area");
        optgroup->append_single_option_line("infill_combination");
        optgroup->append_single_option_line("detect_narrow_internal_solid_infill");
        optgroup->append_single_option_line("detect_floating_vertical_shell");
        optgroup->append_single_option_line("ensure_vertical_shell_thickness");

    page = add_options_page(L("Speed"), "custom-gcode_speed"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Initial layer speed"), L"param_speed_first", 15);
        optgroup->append_single_option_line("initial_layer_speed");
        optgroup->append_single_option_line("initial_layer_infill_speed");
        optgroup->append_single_option_line("initial_layer_travel_speed");
        optgroup->append_single_option_line("slow_down_layers");
        optgroup = page->new_optgroup(L("Other layers speed"), L"param_speed", 15);
        optgroup->append_single_option_line("outer_wall_speed");
        optgroup->append_single_option_line("inner_wall_speed");
        optgroup->append_single_option_line("small_perimeter_speed");
        optgroup->append_single_option_line("small_perimeter_threshold");
        optgroup->append_single_option_line("sparse_infill_speed");
        optgroup->append_single_option_line("internal_solid_infill_speed");
        optgroup->append_single_option_line("vertical_shell_speed");
        optgroup->append_single_option_line("top_surface_speed");
        optgroup->append_single_option_line("gap_infill_speed");
        optgroup->append_single_option_line("support_speed");
        optgroup->append_single_option_line("support_interface_speed");
        optgroup = page->new_optgroup(L("Overhang speed"), L"param_overhang_speed", 15);
        optgroup->append_single_option_line("enable_overhang_speed", "slow-down-for-overhang");
        optgroup->append_single_option_line("overhang_speed_classic", "slow-down-for-overhang");
        optgroup->append_single_option_line("slowdown_for_curled_perimeters");
        optgroup->append_single_option_line("overhang_1_4_speed", "slow-down-for-overhang");
        optgroup->append_single_option_line("overhang_2_4_speed", "slow-down-for-overhang");
        optgroup->append_single_option_line("overhang_3_4_speed", "slow-down-for-overhang");
        optgroup->append_single_option_line("overhang_4_4_speed", "slow-down-for-overhang");
        optgroup->append_single_option_line("overhang_totally_speed", "slow-down-for-overhang");
        optgroup->append_separator();
        optgroup->append_single_option_line("bridge_speed");
        optgroup->append_single_option_line("internal_bridge_speed");
        optgroup->append_single_option_line("smooth_speed_discontinuity_area");
        optgroup->append_single_option_line("smooth_coefficient");

        optgroup = page->new_optgroup(L("Travel speed"), L"param_travel_speed", 15);
        optgroup->append_single_option_line("travel_speed");

        optgroup = page->new_optgroup(L("Acceleration"), L"param_acceleration", 15);
        optgroup->append_single_option_line("default_acceleration");
        optgroup->append_single_option_line("outer_wall_acceleration");
        optgroup->append_single_option_line("inner_wall_acceleration");
        optgroup->append_single_option_line("bridge_acceleration");
        optgroup->append_single_option_line("sparse_infill_acceleration");
        optgroup->append_single_option_line("internal_solid_infill_acceleration");
        optgroup->append_single_option_line("initial_layer_acceleration");
        optgroup->append_single_option_line("top_surface_acceleration");
        optgroup->append_single_option_line("travel_acceleration");
        optgroup->append_single_option_line("initial_layer_travel_acceleration");
        optgroup->append_single_option_line("accel_to_decel_enable");
        optgroup->append_single_option_line("accel_to_decel_factor");
        optgroup->append_single_option_line("travel_short_distance_acceleration");
        optgroup->append_single_option_line("travel_short_distance_threshold");
        optgroup = page->new_optgroup(L("Jerk(XY)"), L"param_jerk", 15);
        optgroup->append_single_option_line("default_jerk");
        optgroup->append_single_option_line("outer_wall_jerk");
        optgroup->append_single_option_line("inner_wall_jerk");
        optgroup->append_single_option_line("infill_jerk");
        optgroup->append_single_option_line("top_surface_jerk");
        optgroup->append_single_option_line("initial_layer_jerk");
        optgroup->append_single_option_line("travel_jerk");
        
        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced", 15);
        optgroup->append_single_option_line("max_volumetric_extrusion_rate_slope", "extrusion-rate-smoothing");
        optgroup->append_single_option_line("max_volumetric_extrusion_rate_slope_segment_length", "extrusion-rate-smoothing");
        optgroup->append_single_option_line("extrusion_rate_smoothing_external_perimeter_only", "extrusion-rate-smoothing");

        optgroup->append_single_option_line("msao_recovery_enable");
        optgroup->append_single_option_line("msao_safe_accel");
        optgroup->append_single_option_line("msao_safe_velocity");

        //optgroup->append_single_option_line("acceleration_limit_mess_enable");
        create_line_with_widget(optgroup.get(), "acceleration_limit_mess_enable", "custom-svg-and-png-bed-textures_124612",[this](wxWindow* parent) { 
                return create_limit_mess_enable_widget("acceleration_limit_mess_enable", parent);
            });
        optgroup->append_single_option_line("acceleration_limit_mess");
        //optgroup->append_single_option_line("speed_limit_to_height_enable");
        create_line_with_widget(optgroup.get(), "speed_limit_to_height_enable", "custom-svg-and-png-bed-textures_124612",[this](wxWindow* parent) { 
                return create_limit_mess_enable_widget("speed_limit_to_height_enable", parent);
            });
        optgroup->append_single_option_line("speed_limit_to_height");

    page = add_options_page(L("Support"), "custom-gcode_support"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Support"), L"param_support");
        optgroup->set_header_widget([this](wxWindow* parent) {
            wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);
            auto* button = new Button(parent, _L("Recommend supports"));
            rescale_support_recommendation_button(button);
            button->SetBackgroundStyle(wxBG_STYLE_PAINT);
            button->SetCursor(wxCURSOR_HAND);
            const char* scope = m_type == Preset::TYPE_MODEL ? "object" : "global";
            BindParameterControlFeedback(*button);
            button->Bind(wxEVT_PAINT, [button](wxPaintEvent&) {
                paint_support_recommendation_button(button);
            });
            button->Bind(EVT_ENABLE_CHANGED, [button](wxCommandEvent& event) {
                button->Refresh(false);
                event.Skip();
            });
            button->Bind(wxEVT_MOUSE_CAPTURE_LOST, [button](wxMouseCaptureLostEvent& event) {
                button->Refresh(false);
                event.Skip();
            });
            button->Bind(wxEVT_DPI_CHANGED, [button](wxDPIChangedEvent& event) {
                rescale_support_recommendation_button(button);
                button->GetParent()->Layout();
                event.Skip();
            });
            button->SetToolTip(button->GetLabel());
            button->Bind(wxEVT_BUTTON, [this, button, scope](wxCommandEvent&) {
                if (button->IsEnabled())
                    OpenActiveAIParameterDiffPanel(this, {{"loading", true}, {"source", "support_recommendation"}, {"scope", scope}});
            });
            sizer->Add(button, 1, wxEXPAND);
            return sizer;
        });
        optgroup->append_single_option_line("enable_support", "support");
        optgroup->append_single_option_line("support_type", "support#support-types");
        optgroup->append_single_option_line("support_style", "support#support-styles");
        optgroup->append_single_option_line("support_threshold_angle", "support#threshold-angle");
        //optgroup->append_single_option_line("raft_first_layer_density");
        //optgroup->append_single_option_line("raft_first_layer_expansion");
        optgroup->append_single_option_line("support_on_build_plate_only");
        optgroup->append_single_option_line("support_critical_regions_only");
        optgroup->append_single_option_line("support_remove_small_overhang");
        //optgroup->append_single_option_line("minimum_support_area");
        //optgroup->append_single_option_line("enforce_support_layers");

        optgroup = page->new_optgroup(L("Support enhancement"), L"param_support_tree");
        optgroup->append_single_option_line("enable_island_detection");
        optgroup->append_single_option_line("island_acceleration_multiplier");
        optgroup->append_single_option_line("tree_support_organic_validate_repair", "support");

        optgroup = page->new_optgroup(L("Raft"), L"param_raft");
        optgroup->append_single_option_line("raft_layers");
        optgroup->append_single_option_line("raft_contact_distance");

        optgroup = page->new_optgroup(L("Support filament"), L"param_support_filament");
        optgroup->append_single_option_line("support_filament", "support#support-filament");
        optgroup->append_single_option_line("support_interface_filament", "support#support-filament");
        optgroup->append_single_option_line("support_interface_not_for_body", "support#support-filament");

        optgroup = page->new_optgroup(L("Support ironing"), L"param_ironing");
        optgroup->append_single_option_line("support_ironing", "support_settings_ironing");
        optgroup->append_single_option_line("support_ironing_pattern", "support_settings_ironing#pattern");
        optgroup->append_single_option_line("support_ironing_flow", "support_settings_ironing#flow");
        optgroup->append_single_option_line("support_ironing_spacing", "support_settings_ironing#line-spacing");
        //optgroup = page->new_optgroup(L("Options for support material and raft"));

        // Support 
        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced");
        optgroup->append_single_option_line("raft_first_layer_density");   // not only for raft, but for support too
        optgroup->append_single_option_line("raft_first_layer_expansion"); // not only for raft, but for support too
        optgroup->append_single_option_line("support_top_z_distance", "support#top-z-distance");
        optgroup->append_single_option_line("support_bottom_z_distance", "support#bottom-z-distance");
        optgroup->append_single_option_line("support_base_pattern", "support#base-pattern");
        optgroup->append_single_option_line("tree_support_wall_count");
        optgroup->append_single_option_line("support_base_pattern_spacing", "support#base-pattern");
        optgroup->append_single_option_line("support_angle");
        optgroup->append_single_option_line("support_interface_top_layers", "support#base-pattern");
        optgroup->append_single_option_line("support_interface_bottom_layers", "support#base-pattern");
        optgroup->append_single_option_line("support_interface_min_area", "support");
        optgroup->append_single_option_line("support_interface_pattern", "support#base-pattern");
        optgroup->append_single_option_line("support_interface_spacing", "support#base-pattern");
        optgroup->append_single_option_line("support_bottom_interface_spacing");
        optgroup->append_single_option_line("support_expansion", "support#base-pattern");
        //optgroup->append_single_option_line("support_interface_loop_pattern");

        optgroup->append_single_option_line("support_object_xy_distance", "support");
        optgroup->append_single_option_line("support_object_first_layer_gap", "support");
        optgroup->append_single_option_line("support_xy_overrides_z", "support");
        optgroup->append_single_option_line("bridge_no_support", "support#base-pattern");
        optgroup->append_single_option_line("max_bridge_length", "support#base-pattern");
        optgroup->append_single_option_line("independent_support_layer_height", "support");
        //optgroup->append_single_option_line("ironing_support_layer", "support");
        optgroup->append_single_option_line("tree_hybrid_cross_height", "support");

        optgroup = page->new_optgroup(L("Tree supports"), L"param_support_tree");
        //optgroup->append_single_option_line("tree_support_tip_diameter");
        optgroup->append_single_option_line("tree_support_branch_distance", "support#tree-support-only-options");
        //optgroup->append_single_option_line("tree_support_branch_distance_organic", "support#tree-support-only-options");
        //optgroup->append_single_option_line("tree_support_top_rate");
        optgroup->append_single_option_line("tree_support_branch_diameter", "support#tree-support-only-options");
        //optgroup->append_single_option_line("tree_support_branch_diameter_organic", "support#tree-support-only-options");
        optgroup->append_single_option_line("tree_support_branch_angle", "support#tree-support-only-options");
        optgroup->append_single_option_line("tree_support_branch_diameter_angle");
        //optgroup->append_single_option_line("tree_support_branch_angle_organic", "support#tree-support-only-options");
        //optgroup->append_single_option_line("tree_support_angle_slow");
        //optgroup->append_single_option_line("tree_support_branch_diameter_double_wall");
        ////optgroup->append_single_option_line("tree_support_wall_count");
        //optgroup->append_single_option_line("tree_support_adaptive_layer_height");
        //optgroup->append_single_option_line("tree_support_auto_brim");
        //optgroup->append_single_option_line("tree_support_brim_width");
        optgroup->append_single_option_line("support_base_pattern_tree");
        optgroup->append_single_option_line("tree_support_wall_count_tree");
        
        update_support_options_visibility();

    page = add_options_page(L("Multimaterial"), "custom-gcode_multi_material"); // ORCA: icon only visible on placeholders

        optgroup = page->new_optgroup(L("Prime tower"), L"param_tower");
        optgroup->m_on_before_change = [this](const std::string& key, const boost::any& value) {
            return on_prime_tower_user_change(key, value);
        };
        optgroup->append_single_option_line("enable_prime_tower");
        optgroup->append_single_option_line("prime_tower_enhance_type");
        optgroup->append_single_option_line("prime_tower_width");
        optgroup->append_single_option_line("prime_tower_rib_wall", "parameter/prime-tower#rib-wall");
        optgroup->append_single_option_line("prime_tower_skip_points", "parameter/prime-tower");
        optgroup->append_single_option_line("prime_tower_enable_framework", "parameter/prime-tower#internal-ribs");
        optgroup->append_single_option_line("prime_volume");
        optgroup->append_single_option_line("bottom_fill_flush_layers");
        optgroup->append_single_option_line("top_fill_flush_layers");
        optgroup->append_single_option_line("skeleton_flush_slowdown_speed");
        optgroup->append_single_option_line("prime_tower_brim_width");
        optgroup->append_single_option_line("wipe_tower_rotation_angle");
        optgroup->append_single_option_line("wipe_tower_cone_angle");
        optgroup->append_single_option_line("wipe_tower_extra_spacing");
        optgroup->append_single_option_line("wipe_tower_max_purge_speed");
        optgroup->append_single_option_line("prime_tower_start_ironing");
        optgroup->append_single_option_line("prime_tower_start_offset");
        optgroup->append_single_option_line("wipe_tower_wipe_before_nozzle_change");
        optgroup->append_single_option_line("prime_tower_corner_rib_length");
        optgroup->append_single_option_line("prime_tower_fillet_wall");
        optgroup->append_single_option_line("wipe_tower_extra_flow");
        optgroup->append_single_option_line("wipe_tower_no_sparse_layers");
        optgroup->append_single_option_line("single_color_time_flush_tower");
        //optgroup->append_single_option_line("single_extruder_multi_material_priming");
        optgroup = page->new_optgroup(L("Filament for Features"), L"param_features_filament");
        optgroup->append_single_option_line("wall_filament");
        optgroup->append_single_option_line("sparse_infill_filament");
        optgroup->append_single_option_line("solid_infill_filament");
        optgroup->append_single_option_line("wipe_tower_filament");

        optgroup = page->new_optgroup(L("Ooze prevention"), L"param_ooze_prevention");
        optgroup->append_single_option_line("ooze_prevention");
        optgroup->append_single_option_line("wait_for_temperature_after_toolchange");
        optgroup->append_single_option_line("standby_temperature_delta");
        optgroup->append_single_option_line("preheat_temperature_delta");
        optgroup->append_single_option_line("preheat_time");
        optgroup->append_single_option_line("preheat_steps");

        optgroup = page->new_optgroup(L("Flush options"), L"param_flush");
        optgroup->append_single_option_line("flush_into_infill", "reduce-wasting-during-filament-change#wipe-into-infill");
        optgroup->append_single_option_line("flush_into_objects", "reduce-wasting-during-filament-change#wipe-into-object");
        optgroup->append_single_option_line("flush_into_support", "reduce-wasting-during-filament-change#wipe-into-support-enabled-by-default");
        optgroup->append_single_option_line("flush_into_skeleton", "reduce-wasting-during-filament-change#wipe-into-infill");
        optgroup = page->new_optgroup(L("Advanced"), L"advanced");
        optgroup->append_single_option_line("interlocking_beam");
        optgroup->append_single_option_line("interface_shells");
        //optgroup->append_single_option_line("mmu_segmented_region_max_width");
        optgroup->append_single_option_line("mmu_segmented_region_interlocking_depth");
        optgroup->append_single_option_line("interlocking_beam_width");
        optgroup->append_single_option_line("interlocking_orientation");
        optgroup->append_single_option_line("interlocking_beam_layer_count");
        optgroup->append_single_option_line("interlocking_depth");
        optgroup->append_single_option_line("interlocking_boundary_avoidance");
#ifdef SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT
        if (m_type == Preset::TYPE_MODEL) {
            optgroup->append_single_option_line("enable_retraction_distance_when_cut_override");
            optgroup->append_single_option_line("retraction_distance_when_cut_override");
        }
#endif // SLIC3R_ENABLE_TIME_ANALYTICS_EXPORT

        page     = add_options_page(L("Others"), "custom-gcode_other"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Skirt"), L"param_skirt");
        optgroup->append_single_option_line("skirt_type");
        optgroup->append_single_option_line("skirt_loops");
        optgroup->append_single_option_line("min_skirt_length");
        optgroup->append_single_option_line("skirt_distance");
        optgroup->append_single_option_line("skirt_height");
        optgroup->append_single_option_line("skirt_speed");
        optgroup->append_single_option_line("draft_shield");
        
        optgroup = page->new_optgroup(L("Brim"), L"param_adhension");
        optgroup->append_single_option_line("brim_type", "auto-brim");
        optgroup->append_single_option_line("brim_width", "auto-brim#manual");
        optgroup->append_single_option_line("brim_object_gap", "auto-brim#brim-object-gap");
        optgroup->append_single_option_line("brim_ears_max_angle");
        optgroup->append_single_option_line("brim_ears_detection_length");

        optgroup = page->new_optgroup(L("Special mode"), L"param_special");
        optgroup->append_single_option_line("slicing_mode");
        optgroup->append_single_option_line("print_sequence", "sequent-print");
        optgroup->append_single_option_line("print_order");
        optgroup->append_single_option_line("spiral_mode", "spiral-vase");
        optgroup->append_single_option_line("ignore_inner_color");
        optgroup->append_single_option_line("spiral_mode_smooth", "spiral-vase#smooth");
        optgroup->append_single_option_line("spiral_mode_max_xy_smoothing", "spiral-vase#max-xy-smoothing");
        optgroup->append_single_option_line("timelapse_type", "Timelapse");


        // Mixed Filaments Configuration (hidden from UI - managed via sidebar panel)
        // optgroup = page->new_optgroup(L("Mixed Filaments"));
        // optgroup->append_single_option_line("mixed_filament_gradient_mode");
        // optgroup->append_single_option_line("mixed_filament_height_lower_bound");
        // optgroup->append_single_option_line("mixed_filament_height_upper_bound");
        // optgroup->append_single_option_line("mixed_filament_advanced_dithering");
        // optgroup->append_single_option_line("mixed_filament_pointillism_pixel_size");
        // optgroup->append_single_option_line("mixed_filament_pointillism_line_gap");
        // optgroup->append_single_option_line("mixed_filament_surface_indentation");
        // optgroup->append_single_option_line("dithering_z_step_size");
        // optgroup->append_single_option_line("dithering_local_z_mode");
        // optgroup->append_single_option_line("dithering_step_painted_zones_only");
        // optgroup->append_single_option_line("mixed_filament_definitions");

        optgroup = page->new_optgroup(L("Fuzzy Skin"), L"fuzzy_skin");  // ← 添加这一行
        optgroup->append_single_option_line("fuzzy_skin");
        optgroup->append_single_option_line("fuzzy_skin_mode");
        optgroup->append_single_option_line("fuzzy_skin_noise_type");
        optgroup->append_single_option_line("fuzzy_skin_point_distance");
        optgroup->append_single_option_line("fuzzy_skin_thickness");
        optgroup->append_single_option_line("fuzzy_skin_scale");
        optgroup->append_single_option_line("fuzzy_skin_octaves");
        optgroup->append_single_option_line("fuzzy_skin_persistence");
        optgroup->append_single_option_line("fuzzy_skin_first_layer");

        optgroup = page->new_optgroup(L("G-code output"), L"param_gcode");
        optgroup->m_on_before_change = [this](const std::string& key, const boost::any& value) {
            bool enable = false;
            if (key != "exclude_object" || m_type != Preset::TYPE_PRINT ||
                !read_bool_value(value, enable) || !enable || m_config->opt_bool(key) ||
                !has_no_tower_flush_conflict(*m_config))
                return false;

            MessageDialog dialog(wxGetApp().plater(),
                _L("To keep purging complete when an object is skipped, filament changes without a prime tower will purge entirely outside the model. This may use more filament. Turn off object exclusion to restore your support and model flushing settings."),
                _L("Enable object exclusion?"), wxICON_WARNING | wxOK | wxCANCEL);
            dialog.SetButtonLabel(wxID_OK, _L("Enable"));
            dialog.SetEscapeId(wxID_CANCEL);
            if (dialog.ShowModal() == wxID_OK)
                return false;

            // The checkbox has changed visually, but the configuration has not been written yet.
            reload_config();
            return true;
        };
        optgroup->append_single_option_line("reduce_infill_retraction");
        optgroup->append_single_option_line("gcode_add_line_number");
        optgroup->append_single_option_line("gcode_comments");
        optgroup->append_single_option_line("gcode_label_objects");
        optgroup->append_single_option_line("exclude_object");

        optgroup = page->new_optgroup(L("Filename format"), L"param_gcode", 0);
        option = optgroup->get_option("filename_format");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.multiline = true;
        // Standalone process editors follow their wrapped content.
        option.opt.height = -1;
        optgroup->append_single_option_line(option);
    
        optgroup = page->new_optgroup(L("Post-processing Scripts"), L"param_gcode", 0);
        option = optgroup->get_option("post_process");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = -1;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Notes"), "note", 0);
        option = optgroup->get_option("notes");
        option.opt.full_width = true;
        option.opt.height = -1;
        optgroup->append_single_option_line(option);

        //set group icon
        for (auto& page : m_pages) {
            for (auto& group : page->m_optgroups)
            {
                std::string icon = OptionConfig::Ins().get_group_icon(group->title.ToStdString());
                if(!icon.empty())
                    group->icon = icon;
            }
        }

        // rebind infill "sparse_infill_density" value changed to 100% event
        rebind_infill_changed_event();


#if 0
    //page = add_options_page(L("Dependencies"), "advanced.png");
    //    optgroup = page->new_optgroup(L("Profile dependencies"));

    //    create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
    //        return compatible_widget_create(parent, m_compatible_printers);
    //    });
    //
    //    option = optgroup->get_option("compatible_printers_condition");
    //    option.opt.full_width = true;
    //    optgroup->append_single_option_line(option);

    //    build_preset_description_line(optgroup.get());
#endif
}

/**
 * Rebinds the infill changed event to handle sparse infill density and pattern changes.
 *
 * @return None
 */
void TabPrint::rebind_infill_changed_event()
{
    PageShp strength_page = get_page(L("Strength"));
    if (strength_page) {
        ConfigOptionsGroupShp optgroup = strength_page->get_optgroup(L("Infill"));
        if (optgroup) {
            optgroup->m_on_change = [this, optgroup](t_config_option_key opt_key, boost::any value) {

                // auto infill_pattern_not_matched = [](const int& infill_pattern) -> bool {
                //     return (infill_pattern != InfillPattern::ipConcentric && infill_pattern != InfillPattern::ipRectilinear &&
                //             infill_pattern != InfillPattern::ipAlignedRectilinear && infill_pattern != InfillPattern::ipHilbertCurve &&
                //             infill_pattern != InfillPattern::ipArchimedeanChords && infill_pattern != InfillPattern::ipOctagramSpiral);

                wxString display_msg = (_L("sparse_infill_density_100"));

                if (!m_postpone_update_ui && (opt_key == "sparse_infill_density")) {
                    // 安全检查：确保 value 不为空且能正确转换为 double
                    if (!value.empty()) {
                        try {
                            if (boost::any_cast<double>(value) >= 100) {
                                boost::any infill_pattern_value = optgroup->get_value("sparse_infill_pattern");
                                if (!infill_pattern_value.empty()) {
                                    int infill_pattern = boost::any_cast<int>(infill_pattern_value);
                                    if (InfillPattern::ipGrid == infill_pattern) {
                                        int response = InfoDialog(parent(), _L("warning"), display_msg, false, wxYES_NO).ShowModal();
                                        if(response == wxID_YES) {
                                            optgroup->set_value("sparse_infill_pattern", int(InfillPattern::ipRectilinear));
                                        }
                                        else {
                                            optgroup->back_to_initial_value("sparse_infill_density");
                                        }
                                    }
                                }
                            }
                        } catch (const boost::bad_any_cast&) {
                            // 转换失败，跳过处理
                        }
                    }
                } else if (!m_postpone_update_ui && (opt_key == "sparse_infill_pattern")) {
                    // 安全检查：确保 value 不为空且能正确转换为 int
                    if (!value.empty()) {
                        try {
                            int infill_pattern = boost::any_cast<int>(value);
                            boost::any sparse_infill_density = optgroup->get_value("sparse_infill_density");
                            if (!sparse_infill_density.empty()) {
                                double infill_density = boost::any_cast<double>(sparse_infill_density);
                                if (infill_density >= 100) {
                                    if (InfillPattern::ipGrid == infill_pattern) {
                                        int response = InfoDialog(parent(), _L("warning"), display_msg, false, wxYES_NO).ShowModal();
                                        if(response == wxID_YES) {
                                            optgroup->set_value("sparse_infill_pattern", int(InfillPattern::ipRectilinear));
                                        }
                                        else{
                                            optgroup->back_to_initial_value("sparse_infill_density");
                                        }
                                    }
                                }
                            }
                        } catch (const boost::bad_any_cast&) {
                            // 转换失败，跳过处理
                        }
                    }
                }

                update_dirty();
                on_value_change(opt_key, value);
            };
        }
    }
}

namespace {

class ParameterSettingsButton final : public Button
{
public:
    ParameterSettingsButton(wxWindow* parent, const wxString& label) : Button(parent, label)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        SetCursor(wxCURSOR_HAND);
        trackInputStates();
        rescale();
        Bind(wxEVT_DPI_CHANGED, [this](wxDPIChangedEvent& event) {
            rescale();
            event.Skip();
        });
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            const wxColour ink = inputTextColour(StateColor::darkModeColorFor("#262E30"));
            renderInput(dc, nullptr, ink);
            dc.SetFont(GetFont());
            dc.SetTextForeground(ink);
            const wxSize size = GetClientSize();
            const wxBitmap icon = create_scaled_bitmap("printer", this, 16, !IsEnabled());
            const wxSize image = icon.GetLogicalSize();
            const int gap = FromDIP(6);
            const wxString text = wxControl::Ellipsize(GetLabel(), dc, wxELLIPSIZE_END,
                                                       std::max(0, size.x - image.x - gap - FromDIP(12)));
            const wxSize extent = dc.GetTextExtent(text);
            const int x = (size.x - image.x - gap - extent.x) / 2;
            dc.DrawBitmap(icon, x, (size.y - image.y) / 2, true);
            dc.DrawText(text, x + image.x + gap, (size.y - extent.y) / 2);
        });
    }

private:
    void rescale()
    {
        SetFont(Label::Body_14);
        const wxSize size = preset_parameter_surface(this) ? preset_input_size(*this) :
            FromDIP(wxSize(settings_process_input_width, settings_process_input_height));
        wxWindow::SetMinSize(size);
        SetMaxSize(size);
        SetSize(size);
    }
};

} // namespace

wxSizer* TabPrint::create_limit_mess_enable_widget(const std::string& title, wxWindow* parent)
{
    auto* btn = new ParameterSettingsButton(parent, _L("Set"));
    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(btn);

    btn->Bind(wxEVT_BUTTON, ([this, title](wxCommandEvent e) {
        if (title == "acceleration_limit_mess_enable") {
            AccelerationAndSpeedLimitDialog dlg("acceleration_limit_mess_enable", _L("Weight limit speed and acceleration"),
                                                          wxGetApp().mainframe);
            dlg.build_dialog(*m_presets->get_selected_preset().config.option<ConfigOptionBool>("acceleration_limit_mess_enable"),
                            *m_presets->get_selected_preset().config.option<ConfigOptionString>("acceleration_limit_mess"),
                            *m_config->option<ConfigOptionBool>("acceleration_limit_mess_enable"),
                            *m_config->option<ConfigOptionString>("acceleration_limit_mess"));
            dlg.Center();
            if (dlg.ShowModal() == wxID_OK) {
                load_key_value("acceleration_limit_mess_enable", dlg.getCheckbox());
                load_key_value("acceleration_limit_mess", dlg.getData());
                update_changed_ui();
                on_presets_changed();
            }
        } else if (title == "speed_limit_to_height_enable") {
            AccelerationAndSpeedLimitDialog dlg("speed_limit_to_height_enable", _L("Height limit speed and acceleration"),
                                                wxGetApp().mainframe);
            dlg.build_dialog(*m_presets->get_selected_preset().config.option<ConfigOptionBool>("speed_limit_to_height_enable"),
                             *m_presets->get_selected_preset().config.option<ConfigOptionString>("speed_limit_to_height"),
                             *m_config->option<ConfigOptionBool>("speed_limit_to_height_enable"),
                             *m_config->option<ConfigOptionString>("speed_limit_to_height"));
            dlg.Center();
            if (dlg.ShowModal() == wxID_OK) {
                load_key_value("speed_limit_to_height_enable", dlg.getCheckbox());
                load_key_value("speed_limit_to_height", dlg.getData());
                update_changed_ui();
                on_presets_changed();
            }
        }
    }));
    return sizer;
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabPrint::reload_config()
{
    this->compatible_widget_reload(m_compatible_printers);
    Tab::reload_config();
}

bool TabPrint::double_wall_color_parameter_changed(const std::string& key, const DynamicPrintConfig& candidate,
                                                   const std::vector<size_t>&) const
{
    const ConfigOption* before = m_config->option(key);
    const ConfigOption* after = candidate.option(key);
    return before != nullptr && after != nullptr && *before != *after;
}

void TabPrint::restore_double_wall_color_parameter()
{
    reload_config();
}

std::vector<size_t> TabPrint::sync_double_wall_color_candidate(DynamicPrintConfig& candidate,
                                                               const std::string& key, int requested_index)
{
    std::vector<size_t> source_indices;
    auto* option = dynamic_cast<ConfigOptionVectorBase*>(candidate.option(key, false));
    if (option != nullptr && !option->empty()) {
        ProcessVariantTabState& state = process_variant_state(this);
        int group_index = m_process_variant_selection;
        if (requested_index >= 0) {
            group_index = -1;
            for (size_t index = 0; index < state.groups.size(); ++index) {
                const std::vector<size_t> indices = process_variant_group_source_indices(
                    candidate, state.groups[index], option->size());
                if (std::find(indices.begin(), indices.end(), size_t(requested_index)) != indices.end()) {
                    group_index = int(index);
                    break;
                }
            }
        }
        if (group_index >= 0 && group_index < int(state.groups.size())) {
            const ProcessVariantGroup& group = state.groups[size_t(group_index)];
            size_t representative_index = requested_index >= 0 ? size_t(requested_index) :
                (group.config_indices.empty() ? 0 : size_t(std::max(0, group.config_indices.front())));
            if (representative_index >= option->size())
                representative_index = 0;
            source_indices = process_variant_group_source_indices(candidate, group, option->size());
            // Match the linked-row write performed after the ordinary field commit.
            for (size_t source_index : source_indices)
                option->set_at(option, source_index, representative_index);
        } else {
            source_indices.push_back(requested_index >= 0 ? size_t(requested_index) : 0);
        }
    }
    return source_indices;
}

bool TabPrint::on_double_wall_color_parameter_change(const std::string& opt_id, const boost::any& value)
{
    const auto [base_key, requested_index] = split_process_variant_option_id(opt_id);
    if (!is_double_wall_color_parameter(base_key) || m_config == nullptr || !m_config->has(base_key))
        return false;
    // Showing a modal dialog may deliver a second focus/change event for this field.
    if (m_handling_double_wall_color_change)
        return true;
    DynamicPrintConfig candidate = *m_config;
    Slic3r::GUI::change_opt_value(candidate, base_key, value, requested_index >= 0 ? requested_index : 0);
    const std::vector<size_t> source_indices = sync_double_wall_color_candidate(candidate, base_key, requested_index);
    return confirm_double_wall_color_parameter(base_key, candidate, source_indices);
}

bool TabPrint::on_double_wall_color_parameter_reset(const std::string& key, const DynamicPrintConfig& reference,
                                                    const std::vector<std::pair<int, int>>& indices)
{
    if (!is_double_wall_color_parameter(key) || m_config == nullptr || !m_config->has(key))
        return false;
    if (m_handling_double_wall_color_change)
        return true;
    DynamicPrintConfig candidate = *m_config;
    auto* option = dynamic_cast<ConfigOptionVectorBase*>(candidate.option(key, false));
    const auto* reference_option = dynamic_cast<const ConfigOptionVectorBase*>(reference.option(key));
    if (reference_option == nullptr) {
        if (const ConfigOptionDef* definition = reference.def()->get(key))
            reference_option = dynamic_cast<const ConfigOptionVectorBase*>(definition->default_value.get());
    }
    if (option == nullptr || reference_option == nullptr || reference_option->empty())
        return false;
    std::vector<size_t> source_indices;
    for (const auto& index : indices) {
        if (index.first < 0)
            continue;
        const size_t reference_index = index.second >= 0 && size_t(index.second) < reference_option->size()
            ? size_t(index.second) : 0;
        option->set_at(reference_option, size_t(index.first), reference_index);
        const std::vector<size_t> linked_indices = sync_double_wall_color_candidate(candidate, key, index.first);
        for (size_t linked_index : linked_indices)
            if (std::find(source_indices.begin(), source_indices.end(), linked_index) == source_indices.end())
                source_indices.emplace_back(linked_index);
    }
    return confirm_double_wall_color_parameter(key, candidate, source_indices);
}

bool TabPrint::confirm_double_wall_color_parameter(const std::string& base_key, const DynamicPrintConfig& candidate,
                                                   const std::vector<size_t>& source_indices)
{
    if (!double_wall_color_parameter_changed(base_key, candidate, source_indices))
        return false;

    Plater* plater = wxGetApp().plater();
    if (plater == nullptr || m_preset_bundle == nullptr)
        return false;
    const auto* physical_colors = m_preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
    if (physical_colors == nullptr)
        return false;
    if (!has_double_wall_filament(physical_colors->values.size(), m_preset_bundle->mixed_filaments))
        return false;

    m_handling_double_wall_color_change = true;
    ScopeGuard reset_guard([this] { m_handling_double_wall_color_change = false; });
    const wxString label = base_key == "wall_sequence" ? _L("Walls printing order") :
                           base_key == "outer_wall_line_width" ? _L("Outer wall line width") :
                                                                _L("Inner wall line width");
    MessageDialog dialog(plater, format_wxstr(_L("Changing %1% will change the expected color of the double-wall mixed filament.\n\nConfirm to recalculate and update its color in the filament panel."), label),
                         _L("Warning"), wxICON_WARNING | wxOK | wxCANCEL);
    dialog.SetEscapeId(wxID_CANCEL);
    const bool accepted = dialog.ShowModal() == wxID_OK;
    if (!accepted)
        restore_double_wall_color_parameter();
    return !accepted;
}

bool TabPrint::enable_prime_tower_for_no_tower_warning()
{
    return on_prime_tower_user_change("enable_prime_tower", boost::any(true));
}

bool TabPrint::on_prime_tower_user_change(const std::string& opt_key, const boost::any& value)
{
    if (m_type != Preset::TYPE_PRINT)
        return false;

    if (opt_key == "prime_tower_enhance_type") {
        const auto* selected = boost::any_cast<int>(&value);
        if (!selected || *selected != static_cast<int>(PrimeTowerEnhanceType::pteCornerRib) ||
            m_config->opt_enum<PrimeTowerEnhanceType>(opt_key) == PrimeTowerEnhanceType::pteCornerRib)
            return false;

        // Reset the two locked fields only when the user enters corner rib mode.
        Slic3r::GUI::change_opt_value(*m_config, opt_key, value);
        m_config->apply_only(prime_tower_system_config(*m_presets), {"prime_tower_width"});
        m_config->set_key_value("prime_tower_rib_wall", new ConfigOptionBool(true));
        update_dirty();
        reload_config();
        on_value_change(opt_key, value);
        return true;
    }

    if (opt_key != "enable_prime_tower")
        return false;

    bool enabled = false;
    if (!read_bool_value(value, enabled) || !m_config->has(opt_key))
        return false;
    if (m_handling_prime_tower_change || m_config->opt_bool(opt_key) == enabled)
        return true;

    m_handling_prime_tower_change = true;
    ScopeGuard reset_guard([this]() { m_handling_prime_tower_change = false; });
    const auto* timelapse = m_config->option<ConfigOptionEnum<TimelapseType>>("timelapse_type");
    const bool smooth_timelapse = timelapse && timelapse->value == tlSmooth;

    DynamicPrintConfig process = *m_config;
    DynamicPrintConfig& printer = m_preset_bundle->printers.get_edited_preset().config;
    DynamicPrintConfig new_printer = printer;
    const bool link_no_tower_options = printer.has("prime_tower_toolchange_at_start") &&
        printer.opt_bool("prime_tower_toolchange_at_start");
    const DynamicPrintConfig& system_process = prime_tower_system_config(*m_presets);
    apply_prime_tower_user_change(process, enabled, link_no_tower_options, &system_process,
                                  m_preset_bundle->filament_presets.size());
    normalize_flush_options(process, {link_no_tower_options, !enabled});
    if (use_no_tower_model_defaults(process, link_no_tower_options))
        apply_no_tower_model_linked_options(process,
            no_tower_model_structure_required(process, link_no_tower_options), system_process);

    // One undo snapshot precedes the switch and all of its linked changes.
    wxGetApp().plater()->take_snapshot("Change prime tower");
    if (!enabled) {
        if (!smooth_timelapse && link_no_tower_options && new_printer.has("multicolor_method"))
            new_printer.set_key_value("multicolor_method", new ConfigOptionBool(true));
        m_no_wipe_printer_backup.capture(printer, new_printer);
        m_no_wipe_process_name = m_presets->get_selected_preset().name;
        m_no_wipe_printer_name = m_preset_bundle->printers.get_selected_preset().name;
    } else if (enabled && m_no_wipe_process_name == m_presets->get_selected_preset().name &&
               m_no_wipe_printer_name == m_preset_bundle->printers.get_selected_preset().name) {
        m_no_wipe_printer_backup.restore(new_printer);
    } else {
        m_no_wipe_printer_backup.clear();
    }

    // Commit both configurations before any callback can refresh the UI.
    const bool printer_changed = !printer.diff(new_printer).empty();
    *m_config = std::move(process);
    printer = std::move(new_printer);
    update_dirty();
    reload_config();
    if (printer_changed) {
        if (Tab* printer_tab = wxGetApp().get_tab(Preset::TYPE_PRINTER)) {
            printer_tab->update_dirty();
            printer_tab->reload_config();
        }
    }
    on_value_change(opt_key, value);
    wxGetApp().plater()->update();
    return true;
}

void TabPrint::on_value_change(const std::string& opt_key, const boost::any& value)
{
    const auto [base_key, source_index] = split_process_variant_option_id(opt_key);
    const ZaaUiReentryAction zaa_reentry_action =
        zaa_ui_reentry_action(base_key, *m_config, ZaaUiChangeScope::Global);
    if (zaa_reentry_action == ZaaUiReentryAction::SuppressEcho)
        return;

    static const std::vector<std::string> automatic_extrusion_width_parameters = {
        "line_width",
        "initial_layer_line_width",
        "outer_wall_line_width",
        "inner_wall_line_width",
        "top_surface_line_width",
        "sparse_infill_line_width",
        "internal_solid_infill_line_width",
        "support_line_width"
    };

    bool        automatic_widths_enabled = false;
    bool        restored_widths          = false;
    std::string preset_name;
    if (base_key == "automatic_extrusion_widths" && m_type == Preset::TYPE_PRINT) {
        automatic_widths_enabled = m_config->opt_bool("automatic_extrusion_widths");
        preset_name              = m_presets->get_edited_preset().name;

        if (automatic_widths_enabled) {
            DynamicPrintConfig backup;
            backup.apply_only(*m_config, automatic_extrusion_width_parameters);
            m_automatic_extrusion_widths_backups[preset_name] = std::move(backup);
        } else {
            const auto backup = m_automatic_extrusion_widths_backups.find(preset_name);
            if (backup != m_automatic_extrusion_widths_backups.end()) {
                m_config->apply_only(backup->second, automatic_extrusion_width_parameters);
                m_automatic_extrusion_widths_backups.erase(backup);
                restored_widths = true;
            }
        }
    }

    if (m_config && (base_key == "interior_coefficient" || base_key == "surface_coefficient" || base_key == "sparse_infill_pattern")) {
        const bool is_field = m_config->has("sparse_infill_pattern") &&
                              m_config->opt_enum<InfillPattern>("sparse_infill_pattern") == ipField;
        if (is_field && m_config->has("interior_coefficient") && m_config->has("surface_coefficient")) {
            const ConfigOptionPercent* interior_opt = m_config->option<ConfigOptionPercent>("interior_coefficient");
            const ConfigOptionPercent* surface_opt  = m_config->option<ConfigOptionPercent>("surface_coefficient");
            if (interior_opt && surface_opt) {

                const double sumlimit = 16.0;
                const double mullimit = 6.0;


                const double old_interior_value = interior_opt->value;
                const double old_surface_value  = surface_opt->value;
                double       interior_value     = std::max(1.0, std::min(sumlimit-1, old_interior_value));
                double       surface_value      = std::max(1.0, std::min(sumlimit-1, old_surface_value));
                // Enforce the sum and ratio together; a separate ratio clamp
                // could otherwise turn (1, 15) into (2.5, 15), exceeding the sum.
                const double max_other = sumlimit * mullimit / (mullimit + 1.0);
                if (base_key == "surface_coefficient") {
                    interior_value = std::min(interior_value, max_other);
                    surface_value = std::clamp(surface_value, std::max(1.0, interior_value / mullimit),
                                              std::min(sumlimit - interior_value, interior_value * mullimit));
                } else {
                    surface_value = std::min(surface_value, max_other);
                    interior_value = std::clamp(interior_value, std::max(1.0, surface_value / mullimit),
                                               std::min(sumlimit - surface_value, surface_value * mullimit));
                }

                auto update_coefficient = [this](const std::string& key, double old_value, double new_value) {
                    if (std::abs(old_value - new_value) <= 0.0001)
                        return;
                    m_config->set_key_value(key, new ConfigOptionPercent(new_value));
                    if (m_active_page) {
                        if (Field* field = m_active_page->get_field(key))
                            field->set_value(double_to_string(new_value), false);
                    }
                    update_dirty();
                };
                update_coefficient("interior_coefficient", old_interior_value, interior_value);
                update_coefficient("surface_coefficient", old_surface_value, surface_value);
            }
        }
    }

    if (sync_process_nozzle_variant_rows(base_key, source_index))
        update_dirty();
    bool normalized_zaa = false;
    if (m_type == Preset::TYPE_PRINT) {
        bool enabled = false;
        // Global Spiral normally stays on the upstream validation path because
        // it also owns timelapse adjustments. A queued competing enable must
        // still reach the central guard so its pre-written field value is reset.
        const bool reject_reentrant_spiral = base_key == "spiral_mode" &&
            zaa_reentry_action == ZaaUiReentryAction::RejectCompetingEnable;
        if ((base_key != "spiral_mode" || reject_reentrant_spiral) &&
            zaa_ui_changed_feature_enabled(base_key, *m_config, enabled)) {
            const ZaaUiNormalizationRequest request { base_key, ZaaUiChangeScope::Global, enabled };
            normalized_zaa = wxGetApp().plater()->apply_zaa_ui_normalization(request, {}, m_config, false);
        }
    }

    // Propagate the normalized value, so a rejected feature is also disabled in
    // the Plater/background configuration instead of being reverted in the UI only.
    Tab::on_value_change(base_key, value);

    // The enable confirmation may switch the option back off. Do not retain a stale backup in that case.
    if (automatic_widths_enabled && !m_config->opt_bool("automatic_extrusion_widths"))
        m_automatic_extrusion_widths_backups.erase(preset_name);

    if (restored_widths) {
        reload_config();
        update_dirty();
    }

    if (normalized_zaa) {
        reload_config();
        update_dirty();
    }

    if (base_key == "fuzzy_skin" && !m_config_manipulation.is_applying() &&
        fuzzy_skin_enabled(*m_config) && m_preset_bundle != nullptr &&
        has_listed_double_wall_filament(m_preset_bundle->mixed_filaments))
        warn_double_wall_surface_effect();

}

void TabPrint::update_description_lines()
{
    Tab::update_description_lines();

    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return;

    if (m_active_page && m_active_page->title() == "Layers and perimeters" &&
        m_recommended_thin_wall_thickness_description_line && m_top_bottom_shell_thickness_explanation)
    {
        m_recommended_thin_wall_thickness_description_line->SetText(
            from_u8(PresetHints::recommended_thin_wall_thickness(*m_preset_bundle)));
        m_top_bottom_shell_thickness_explanation->SetText(
            from_u8(PresetHints::top_bottom_shell_thickness_explanation(*m_preset_bundle)));
    }

}

void TabPrint::set_wipe_tower_plate(ObjectID plate_id, WipeTowerPolicy::Plate plate)
{
    if (m_tower_plate_id == plate_id && m_tower_plate.route == plate.route &&
        m_tower_plate.common_shell == plate.common_shell)
        return;
    m_tower_plate_id = plate_id;
    m_tower_plate = plate;
    refresh_wipe_tower_options();
}

static wxString tower_option_help(const WipeTowerPolicy::Plate& plate, const std::string& key,
                                  WipeTowerPolicy::FieldState state)
{
    using WipeTowerPolicy::FieldState;
    using WipeTowerPolicy::Route;
    switch (state) {
    case FieldState::Pending:
        return _L("Tower settings for this plate are pending until the model and nozzle mapping are ready.");
    case FieldState::Automatic:
        return _L("Square mode or corner ribs set the tower width automatically. The manual width is saved.");
    case FieldState::Unsupported:
        if (key == "prime_tower_skip_points")
            return _L("Mixed-diameter towers need closed walls to support the next wall. Gaps are disabled on this plate.");
        if (key == "wipe_tower_extra_interlayer_wipe_layers")
            return _L("Nozzles print at different layer heights on this plate. There is no shared layer count for extra interlayer wipes.");
        break;
    case FieldState::NeedsShell:
        return _L("Corner ribs and the stabilizing cone require a shared outer wall. The selected filaments need separate walls.");
    case FieldState::Editable:
        break;
    }

    if (plate.route == Route::NoTower && key == "enable_prime_tower")
        return _L("This plate needs no prime tower. The process settings are kept.");
    if (plate.route != Route::Mixed)
        return {};
    if (key == "enable_prime_tower" || state == FieldState::Unsupported)
        return _L("This plate uses a mixed-diameter tower. Switch to a plate with a regular tower to edit settings unavailable here.");
    if (key == "prime_tower_start_offset")
        return _L("On a mixed-diameter tower, the purge starts inside the first line. The nozzle fills the short end first. Short lines limit the offset.");
    if (key == "wipe_tower_extra_spacing")
        return _L("Sets the target spacing above the first layer. Rows stay aligned for support. Material changes and uneven partitions may require closer spacing.");
    if (key == "wipe_tower_extra_flow")
        return _L("Wider purge lines and support tracks above the first layer may reduce print speed. The target purge volume and outer wall width stay the same.");
    if (key == "prime_tower_start_ironing")
        return _L("The nozzle moves back and forth over the printed start of the first purge line without adding material.");
    if (key == "prime_tower_brim_width")
        return _L("This plate uses the saved brim width on the first layer of the mixed-diameter tower. Set it to 0 mm to disable the brim.");
    if (key == "prime_tower_enable_framework")
        return _L("Keeps each partition at its full depth and retains the support grid even where the purge lines alone could support the next layer.");
    if (key == "wipe_tower_cone_angle")
        return _L("The cone extends beyond the wall only where its radius exceeds half the wall depth. Each layer must rest on the wall below.");
    if (key == "prime_tower_enhance_type")
        return plate.common_shell
            ? _L("Corner ribs and the cone follow the shared wall. A chamfer tapers inward from the brim by one loop per wall layer, starting within 3 mm.")
            : _L("Separate walls support a chamfer where the brim is present. The taper stops when the wall depth changes. Corner ribs and the cone require a shared wall.");
    if (key == "prime_volume")
        return _L("For a normal filament change, the minimum volume on the tower is the larger of this value and the filament's minimum purge volume.");
    if (key == "wipe_tower_max_purge_speed")
        return _L("This is a speed limit. The tower also respects path speed, first-layer speed and the filament flow limit.");
    return {};
}

void TabPrint::refresh_wipe_tower_options()
{
    if (m_type != Preset::TYPE_PRINT || !m_active_page || !m_config || !m_preset_bundle)
        return;
    using WipeTowerPolicy::FieldState;
    using WipeTowerPolicy::Route;
    for (const auto& group : m_active_page->m_optgroups) {
        if (!group->get_line("enable_prime_tower") || group->fields().empty())
            continue;

        WipeTowerPolicy::Plate plate = m_tower_plate;
        const auto& printer = m_preset_bundle->printers.get_edited_preset();
        const bool enabled = m_config->opt_bool("enable_prime_tower");
        if (!enabled || !is_multi_diameter_execution_candidate(printer.config, m_preset_bundle->project_config)) {
            plate = {};
        } else {
            auto* plater = wxGetApp().plater();
            const PartPlate* current = plater && plater->get_partplate_list().get_plate_count() > 0
                ? plater->get_partplate_list().get_curr_plate() : nullptr;
            if (!current || current->id() != m_tower_plate_id || m_preset_bundle->m_project_filament_mapping_pending)
                plate = {Route::Pending};
        }

        const auto* model = printer.config.option<ConfigOptionString>("printer_model");
        const bool is_k3 = model && creality::is_creality_k3_printer_from_string(model->value);
        const bool multi_diameter = multi_nozzle_diameter_mode_enabled(m_preset_bundle->project_config);
        const bool automatic = WipeTowerPolicy::automatic_width(enabled, m_config->opt_bool("prime_tower_rib_wall"),
            m_config->opt_enum<PrimeTowerEnhanceType>("prime_tower_enhance_type") == PrimeTowerEnhanceType::pteCornerRib);

        // Availability composes with toggle_field(), including preset locks. Never replace a stored value.
        for (const auto& [key, field] : group->fields()) {
            Line* line = group->get_line(key);
            if (!line || !field)
                continue;
            const auto state = WipeTowerPolicy::field_state(plate, key, automatic, is_k3, multi_diameter);
            line->context_tooltip = tower_option_help(plate, key, state);
            line->automatic_value = state == FieldState::Automatic ? _L("Auto") : wxString{};
            // Disabling a focused editor can synchronously send a focus-loss change.
            const bool blocked = std::exchange(field->m_disable_change_event, true);
            field->set_ui_available(WipeTowerPolicy::available(state));
            field->m_disable_change_event = blocked;
        }
        group->refresh();
        break;
    }
}

static bool show_single_color_time_flush_tower(const DynamicPrintConfig& printer)
{
    const auto* interval = printer.option<ConfigOptionFloat>("time_flush_interval");
    return interval && interval->value > 0.;
}

void TabPrint::toggle_options()
{
    if (!m_active_page) return;
    // BBS: whether the preset is Bambu Lab printer
    if (m_preset_bundle) {
        bool is_BBL_printer = wxGetApp().preset_bundle->is_bbl_vendor();
        m_config_manipulation.set_is_BBL_Printer(is_BBL_printer);
        bool is_CX_printer = wxGetApp().preset_bundle->is_cx_vendor();
        m_config_manipulation.set_is_CX_Printer(is_CX_printer);
    }

    m_config_manipulation.toggle_print_fff_options(m_config, m_type < Preset::TYPE_COUNT);
    if (m_type == Preset::TYPE_PRINT)
        toggle_line("single_color_time_flush_tower", show_single_color_time_flush_tower(m_preset_bundle->printers.get_edited_preset().config));
    const bool suspended = m_preset_bundle && no_tower_flush_suspended(*m_config,
        current_printer_in_plate_toolchange(), m_preset_bundle->filament_presets.size());
    const wxString flush_tooltip = suspended ?
        _L("Object exclusion is enabled. All purging takes place outside the model. Turn off object exclusion in G-code output to restore these settings.") : wxString{};
    const bool camera_tower = m_config->has("timelapse_type") && m_config->opt_enum<TimelapseType>("timelapse_type") == tlSmooth;
    for (const auto& group : m_active_page->m_optgroups) {
        group->update_overhang_visibility();
        if (Line* line = group->get_line("flush_into_support"))
            line->context_tooltip = flush_tooltip;
        if (Line* line = group->get_line("flush_into_skeleton"))
            line->context_tooltip = flush_tooltip;
        if (Line* line = group->get_line("flush_into_objects"))
            line->context_tooltip = camera_tower ? flush_tooltip : wxString{};
    }

    Field *field = m_active_page->get_field("support_style");
    auto   support_type = m_config->opt_enum<SupportType>("support_type");
    if (auto choice = dynamic_cast<Choice*>(field)) {
        auto def = print_config_def.get("support_style");
        std::vector<int> enum_set_normal = {smsDefault, smsGrid, smsSnug };
        std::vector<int> enum_set_tree   = { smsDefault, smsTreeSlim, smsTreeStrong, smsTreeHybrid, smsTreeOrganic };
        auto &           set             = is_tree(support_type) ? enum_set_tree : enum_set_normal;
        auto &           opt             = const_cast<ConfigOptionDef &>(field->m_opt);
        auto             cb              = dynamic_cast<ComboBox *>(choice->window);
        opt.enum_values.clear();
        opt.enum_labels.clear();
        cb->Clear();
        for (auto i : set) {
            opt.enum_values.push_back(def->enum_values[i]);
            opt.enum_labels.push_back(def->enum_labels[i]);
            cb->Append(_(def->enum_labels[i]));
        }
        const auto current_style = m_config->opt_enum<SupportMaterialStyle>("support_style");
        const bool current_style_available = std::find(set.begin(), set.end(), current_style) != set.end();
        const auto style_to_display = current_style_available ? current_style : smsDefault;
        cb->SetValue(_(def->enum_labels[style_to_display]));
    }


    Field* field2   = m_active_page->get_field("sparse_infill_pattern");
    if (auto choice2 = dynamic_cast<Choice*>(field2)) {
        bool             has_ai_infill   = m_config->opt_bool("ai_infill");
        auto             def2            = print_config_def.get("sparse_infill_pattern");
        std::vector<int> enum_set_AI     = {
            ipRectilinear,
            ipGrid,
        }; //{ipRectilinear,ipGrid};
        std::vector<int> enum_set_Normal = {
            ipConcentric,
            ipRectilinear,
            ipGrid,
            ipLine,
            ipCubic,
            ipTriangles,
            ipStars,
            ipGyroid,
            ipHoneycomb,
            ipAdaptiveCubic,
            ipAlignedRectilinear,            
            ip3DHoneycomb,
            ipHilbertCurve,
            ipArchimedeanChords,
            ipOctagramSpiral,
            ipSupportCubic,
            ipLightning,
            ipCrossHatch,
            ipCross,
            ipCross3d,
            ipquarter_cubic,
            iptetrahedral,
            ipTpmsD,
            ipGradualTpmsG,
            ipGradualTpmsD,
            ipGradualTpmsFK,
            ipTpmsFK,
            ipZigZag,
            ipCrossZag,
            ipLockedZag,
            ipLateralHoneycomb,
            ipLateralLattice,
            ipField,
        }; 
        auto& set2        = has_ai_infill ? enum_set_AI : enum_set_Normal;
        auto& opt2        = const_cast<ConfigOptionDef&>(field2->m_opt);
        auto  cb2         = dynamic_cast<ComboBox*>(choice2->window);
        auto  pre_count   = opt2.enum_values.size();
        bool  pre_is_same = pre_count == set2.size();
        if (!pre_is_same) {
            opt2.enum_values.clear();
            opt2.enum_labels.clear();
            if (cb2->icons_backup.size() < cb2->GetCount())
            {
                cb2->GetItemBitmaps(cb2->icons_backup);
            }
            cb2->Clear();
            for (auto i : set2) {
                opt2.enum_values.push_back(def2->enum_values[i]);
                opt2.enum_labels.push_back(def2->enum_labels[i]);
                cb2->Append(_(def2->enum_labels[i]), cb2->icons_backup[i]);
            }
            const InfillPattern current_pattern = m_config->opt_enum<InfillPattern>("sparse_infill_pattern");
            auto selected = std::find(set2.begin(), set2.end(), int(current_pattern));
            if (selected == set2.end())
                selected = std::find(set2.begin(), set2.end(), int(has_ai_infill ? ipGrid : ipCrossHatch));
            cb2->SetSelection(int(std::distance(set2.begin(), selected)));

            if (*selected != int(current_pattern)) {
                DynamicPrintConfig new_conf = *m_config;
                new_conf.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(InfillPattern(*selected)));
                m_config_manipulation.apply(m_config, &new_conf);
            }
        }
    }

    //ipGradualTpmsG, ipGradualTpmsD, ipGradualTpmsFK,
    auto cur_infillpattern_type = m_config->opt_enum<InfillPattern>("sparse_infill_pattern");
    bool is_gradual_tpms = std::set<InfillPattern>{ipGradualTpmsG, ipGradualTpmsD, ipGradualTpmsFK}.count(cur_infillpattern_type) != 0;
    bool is_field = (cur_infillpattern_type == ipField);
    toggle_line("tpms_start_infill_density", is_gradual_tpms);
    toggle_line("tpms_end_infill_density", is_gradual_tpms);
    toggle_line("tpms_gradual_direction", is_gradual_tpms);
    toggle_line("interior_coefficient", is_field);
    toggle_line("surface_coefficient", is_field);
    toggle_line("cell_type", is_field);
    toggle_line("sparse_infill_density", !is_gradual_tpms && !is_field);

    toggleByUserMode();
    refresh_wipe_tower_options();
}

void TabPrint::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return; // ys_FIXME

    m_update_cnt++;

    // ysFIXME: It's temporary workaround and should be clewer reworked:
    // Note: This workaround works till "enable_support" and "overhangs" is exclusive sets of mutually no-exclusive parameters.
    // But it should be corrected when we will have more such sets.
    // Disable check of the compatibility of the "enable_support" and "overhangs" options for saved user profile
    // NOTE: Initialization of the support_material_overhangs_queried value have to be processed just ones
    if (!m_config_manipulation.is_initialized_support_material_overhangs_queried())
    {
        const Preset& selected_preset = m_preset_bundle->prints.get_selected_preset();
        bool is_user_and_saved_preset = !selected_preset.is_system && !selected_preset.is_dirty;
        bool support_material_overhangs_queried = m_config->opt_bool("enable_support") && !m_config->opt_bool("detect_overhang_wall");
        m_config_manipulation.initialize_support_material_overhangs_queried(is_user_and_saved_preset && support_material_overhangs_queried);
    }

    if (normalize_flush_options(*m_config, {current_printer_in_plate_toolchange(), false}))
        // Refresh cleared imported/restored values without dispatching object writeback.
        TabPrint::reload_config();
    m_config_manipulation.update_print_fff_config(m_config, m_type < Preset::TYPE_COUNT, m_type == Preset::TYPE_PLATE);

    // Loading/refreshing a preset must not apply mode-switch defaults.
    // The explicit prime-tower field transaction owns those changes.

    update_description_lines();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    m_update_cnt--;

    if (m_update_cnt==0) {
        toggle_options();

        // update() could be called during undo/redo execution
        // Update of objectList can cause a crash in this case (because m_objects doesn't match ObjectList)
        if (m_type != Preset::TYPE_MODEL && !wxGetApp().plater()->inside_snapshot_capture())
            wxGetApp().obj_list()->update_and_show_object_settings_item();

        wxGetApp().mainframe->on_config_changed(m_config);
    }
}

void TabPrint::clear_pages()
{
    Tab::clear_pages();

    m_recommended_thin_wall_thickness_description_line = nullptr;
    m_top_bottom_shell_thickness_explanation = nullptr;
}


//BBS: GUI refactor

static std::vector<std::string> intersect(std::vector<std::string> const& l, std::vector<std::string> const& r)
{
    std::vector<std::string> t;
    std::copy_if(r.begin(), r.end(), std::back_inserter(t), [&l](auto & e) { return std::find(l.begin(), l.end(), e) != l.end(); });
    return t;
}

static std::vector<std::string> concat(std::vector<std::string> const& l, std::vector<std::string> const& r)
{
    std::vector<std::string> t;
    std::set_union(l.begin(), l.end(), r.begin(), r.end(), std::back_inserter(t));
    return t;
}

static std::vector<std::string> substruct(std::vector<std::string> const& l, std::vector<std::string> const& r)
{
    std::vector<std::string> t;
    std::copy_if(l.begin(), l.end(), std::back_inserter(t), [&r](auto & e) { return std::find(r.begin(), r.end(), e) == r.end(); });
    return t;
}

static std::unique_ptr<ConfigOption> new_nil_process_variant_option(ConfigOptionType type, size_t size)
{
    std::unique_ptr<ConfigOption> option;
    switch (type) {
    case coBools:
        option = std::make_unique<ConfigOptionBoolsNullable>(
            std::initializer_list<unsigned char>{ConfigOptionBoolsNullable::nil_value()});
        break;
    case coInts:
        option = std::make_unique<ConfigOptionIntsNullable>(1, ConfigOptionIntsNullable::nil_value());
        break;
    case coFloats:
        option = std::make_unique<ConfigOptionFloatsNullable>(1, ConfigOptionFloatsNullable::nil_value());
        break;
    case coPercents:
        option = std::make_unique<ConfigOptionPercentsNullable>(1, ConfigOptionPercentsNullable::nil_value());
        break;
    case coFloatsOrPercents:
        option = std::make_unique<ConfigOptionFloatsOrPercentsNullable>(
            1, ConfigOptionFloatsOrPercentsNullable::nil_value());
        break;
    default:
        return {};
    }
    dynamic_cast<ConfigOptionVectorBase*>(option.get())->resize(size);
    return option;
}

static std::unique_ptr<ConfigOption> clone_sparse_process_variant_option(
    const ConfigOptionVectorBase* source, ConfigOptionType type, size_t size)
{
    std::unique_ptr<ConfigOption> result = new_nil_process_variant_option(type, size);
    auto* result_values = dynamic_cast<ConfigOptionVectorBase*>(result.get());
    if (source == nullptr || result_values == nullptr || source->type() != type)
        return result;
    for (size_t index = 0; index < std::min(size, source->size()); ++index)
        if (!source->is_nil(index))
            result_values->set_at(source, index, index);
    return result;
}


static void clear_unused_local_process_parameter_identity(DynamicPrintConfig& config)
{
    for (const std::string& key : print_options_with_variant) {
        if (!is_process_variant_option(key))
            continue;
        const auto* value = dynamic_cast<const ConfigOptionVectorBase*>(config.option(key));
        if (value != nullptr && !value->is_nil())
            return;
    }
    // Do not leave multi-row nil vectors without their identity columns.
    for (const std::string& key : print_options_with_variant)
        if (is_process_variant_option(key))
            config.erase(key);
    config.erase("print_nozzle_types");
    config.erase("print_extruder_variant");
    config.erase("print_nozzle_variant");
    config.erase("print_extruder_id");
}

static DynamicPrintConfig edited_local_process_parameter(
    const DynamicPrintConfig& original, const DynamicPrintConfig& reference,
    const std::string& key, const std::vector<size_t>& reference_rows, bool reset)
{
    DynamicPrintConfig result = original;
    if (has_nozzle_type_parameters(reference) &&
        nozzle_type_parameter_storage(NozzleParameterTable::Process, key) == NozzleTypeParameterStorage::Common) {
        if (reset)
            result.erase(key);
        else if (const auto* value = reference.option(key))
            result.set_key_value(key, value->clone());
        return result;
    }
    prepare_local_process_parameter_table(result, reference);
    const auto* source = dynamic_cast<const ConfigOptionVectorBase*>(reference.option(key));
    if (source == nullptr)
        throw ConfigurationError("Missing shared process parameter: " + key);
    auto* values = dynamic_cast<ConfigOptionVectorBase*>(result.option(key, false));
    if (values == nullptr) {
        const auto* identities = result.option<ConfigOptionStrings>("print_nozzle_types");
        std::unique_ptr<ConfigOption> sparse = new_nil_process_variant_option(source->type(), identities->size());
        if (sparse == nullptr)
            throw ConfigurationError("Unsupported local process parameter type: " + key);
        result.set_key_value(key, sparse.release());
        values = dynamic_cast<ConfigOptionVectorBase*>(result.option(key, false));
    }
    std::unique_ptr<ConfigOption> nil_value = new_nil_process_variant_option(source->type(), 1);
    for (size_t reference_row : reference_rows) {
        const int local_row = local_process_parameter_row(result, reference, reference_row);
        const int value_index = nozzle_parameter_value_index(reference, NozzleParameterTable::Process, key, reference_row);
        if (local_row < 0 || value_index < 0)
            throw ConfigurationError("Cannot match a local process parameter row: " + key);
        values->set_at(reset ? nil_value.get() : source, size_t(local_row), reset ? 0 : size_t(value_index));
    }
    if (values->is_nil())
        result.erase(key);
    clear_unused_local_process_parameter_identity(result);
    return result;
}

static std::vector<size_t> process_variant_group_source_indices(
    const DynamicPrintConfig& config, const ProcessVariantGroup& group, size_t option_size)
{
    std::set<std::pair<std::string, int>> identities;
    const auto* extruder_variants = config.option<ConfigOptionStrings>("print_extruder_variant");
    const auto* nozzle_variants = config.option<ConfigOptionInts>("print_nozzle_variant");
    if (extruder_variants != nullptr && nozzle_variants != nullptr) {
        for (int raw_index : group.config_indices) {
            if (raw_index >= 0 && size_t(raw_index) < extruder_variants->size() &&
                size_t(raw_index) < nozzle_variants->size())
                identities.emplace(extruder_variants->values[size_t(raw_index)],
                                   nozzle_variants->values[size_t(raw_index)]);
        }
    }

    std::vector<size_t> result;
    const size_t selector_size = extruder_variants == nullptr || nozzle_variants == nullptr
        ? 0 : std::min(extruder_variants->size(), nozzle_variants->size());
    for (size_t index = 0; index < std::min(option_size, selector_size); ++index)
        if (identities.count({extruder_variants->values[index], nozzle_variants->values[index]}) != 0)
            result.emplace_back(index);
    if (result.empty())
        for (int raw_index : group.config_indices)
            if (raw_index >= 0 && size_t(raw_index) < option_size)
                result.emplace_back(size_t(raw_index));
    sort_remove_duplicates(result);
    return result;
}

TabPrintModel::TabPrintModel(ParamsPanel* parent, std::vector<std::string> const & keys)
    : TabPrint(parent, Preset::TYPE_MODEL)
    , m_keys(intersect(Preset::print_options(), keys))
    , m_prints(Preset::TYPE_MODEL, Preset::print_options(), static_cast<const PrintRegionConfig&>(FullPrintConfig::defaults()))
{
    m_opt_status_value = osInitValue | osSystemValue;
    m_is_default_preset = true;
}

void TabPrintModel::build()
{
    m_presets = &m_prints;
    TabPrint::build();
    init_options_list();

    auto page = add_options_page(L("Frequent"), "empty");
        auto optgroup = page->new_optgroup("");
            optgroup->append_single_option_line("layer_height");
            optgroup->append_single_option_line("sparse_infill_density");
            optgroup->append_single_option_line("wall_loops");
            optgroup->append_single_option_line("enable_support", "support");
    m_pages.pop_back();
    m_pages.insert(m_pages.begin(), page);

    for (auto p : m_pages) {
        for (auto g : p->m_optgroups) {
            auto & lines = const_cast<std::vector<Line>&>(g->get_lines());
            for (auto & l : lines) {
                auto & opts = const_cast<std::vector<Option>&>(l.get_options());
                opts.erase(std::remove_if(opts.begin(), opts.end(), [this](auto & o) {
                    return !has_key(o.opt.opt_key);
                }), opts.end());
                l.undo_to_sys = true;
            }
            lines.erase(std::remove_if(lines.begin(), lines.end(), [](auto & l) {
                return l.get_options().empty();
            }), lines.end());
            // TODO: remove items from g->m_options;
            g->have_sys_config = [this] { m_back_to_sys = true; return true; };
        }
        p->m_optgroups.erase(std::remove_if(p->m_optgroups.begin(), p->m_optgroups.end(), [](auto & g) {
            return g->get_lines().empty();
        }), p->m_optgroups.end());
    }
    m_pages.erase(std::remove_if(m_pages.begin(), m_pages.end(), [](auto & p) {
        return p->m_optgroups.empty();
    }), m_pages.end());
}

void TabPrintModel::set_model_config(std::map<ObjectBase *, ModelConfig *> const & object_configs)
{
    ModelConfigEntries entries;
    entries.reserve(object_configs.size());
    for (const auto& object_config : object_configs)
        entries.emplace_back(object_config.first, object_config.second);
    set_model_config_entries(std::move(entries));
}

void TabPrintModel::set_model_config_entries(ModelConfigEntries object_configs)
{
    ParameterSwitchTrace trace("Tab.model_config", this);
    trace.note("STATE", " objects=", object_configs.size(), " type=", int(m_type));
    m_object_configs = std::move(object_configs);
    BOOST_LOG_TRIVIAL(warning) << "[TabPrintModel::set_model_config] this=" << this << ", type=" << (int)m_type
                              << ", objects=" << m_object_configs.size();
    if (!m_object_configs.empty()) {
        auto it = m_object_configs.begin();
        BOOST_LOG_TRIVIAL(warning) << "[TabPrintModel::set_model_config] first obj=" << it->first << ", cfg_ptr=" << it->second;
    }
    trace.note("COPY_BEGIN");
    m_prints.get_selected_preset().config.apply(*m_parent_tab->m_config);
    trace.note("COPY_END_UPDATE_BEGIN");
    update_model_config();
    trace.note("UPDATE_END");
}

void TabPrintModel::update_model_config()
{
    if (m_config_manipulation.is_applying()) {
        return;
    }
    if (m_type == Preset::TYPE_MODEL)
        if (Tab* process_tab = wxGetApp().get_tab(Preset::TYPE_PRINT); process_tab != nullptr)
            process_tab->update_process_extruder_switch(false);

    m_config->apply(*m_parent_tab->m_config);
    if (has_nozzle_type_parameters(*m_config)) {
        // Rebuilding the effective UI copy must not retain the previous preset's
        // diameter/physical selector columns. ModelConfig originals stay intact.
        for (const char* key : {"print_nozzle_variant", "print_extruder_id", "printer_nozzle_variant",
                              "printer_extruder_id", "filament_nozzle_variant", "print_extruder_variant",
                              "printer_extruder_variant", "filament_extruder_variant"})
            m_config->erase(key);
    }
    if (m_type != Preset::TYPE_PLATE) {
        if (auto* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate())
            m_config->apply(*plate->config());
    }
    m_null_keys.clear();
    if (m_type == Preset::TYPE_MODEL) {
        m_all_keys.clear();
        std::vector<std::string> scalar_null_keys;
        const bool shared_parameters = has_nozzle_type_parameters(*m_config);
        std::vector<DynamicPrintConfig> inherited_configs;
        std::vector<DynamicPrintConfig> local_configs;
        if (shared_parameters) {
            try {
                const DynamicPrintConfig& printer = m_preset_bundle->printers.get_edited_preset().config;
                prepare_nozzle_parameter_table_for_editing(*m_config, NozzleParameterTable::Process, &printer);
                inherited_configs.reserve(m_object_configs.size());
                local_configs.reserve(m_object_configs.size());
                for (const auto& entry : m_object_configs) {
                    // Each part/height range inherits its own object, even when
                    // the selected entries belong to different parent objects.
                    DynamicPrintConfig inherited = *wxGetApp().get_tab(Preset::TYPE_PRINT)->get_config();
                    inherited.apply_only(*wxGetApp().plate_tab->get_config(), plate_keys);
                    prepare_nozzle_parameter_table_for_editing(inherited, NozzleParameterTable::Process, &printer);
                    ModelObject* owner = zaa_owner_model_object(entry.first);
                    if (owner != nullptr && &owner->config != entry.second)
                        apply_local_process_parameter_overrides(inherited, owner->config.get());
                    DynamicPrintConfig local = entry.second->get();
                    prepare_local_process_parameter_table(local, inherited);
                    inherited_configs.emplace_back(std::move(inherited));
                    local_configs.emplace_back(std::move(local));
                }
            } catch (const ConfigurationError& error) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << error.what();
                m_back_to_sys = false;
                TabPrint::reload_config();
                return;
            }
        }
        const DynamicPrintConfig global_config = *m_config;
        for (const std::string& key : m_keys) {
            ConfigOption* target = m_config->option(key, false);
            const ConfigOption* global_option = global_config.option(key);
            if (target == nullptr || global_option == nullptr)
                continue;

            auto* target_values = dynamic_cast<ConfigOptionVectorBase*>(target);
            const auto* global_values = dynamic_cast<const ConfigOptionVectorBase*>(global_option);
            const bool variant_option = is_process_variant_option(key) &&
                                        target_values != nullptr && global_values != nullptr;
            if (!variant_option) {
                const ConfigOption* first_effective = nullptr;
                bool any_override = false;
                bool mixed = false;
                for (const auto& object_config : m_object_configs) {
                    const ConfigOption* local = object_config.second->option(key);
                    any_override |= local != nullptr;
                    const ConfigOption* effective = local == nullptr ? global_option : local;
                    if (first_effective == nullptr)
                        first_effective = effective;
                    else if (*first_effective != *effective)
                        mixed = true;
                }
                if (any_override)
                    m_all_keys.emplace_back(key);
                if (mixed) {
                    m_null_keys.emplace_back(key);
                    scalar_null_keys.emplace_back(key);
                }
                else if (first_effective != nullptr)
                    target->set(first_effective);
                continue;
            }

            const std::vector<std::string> global_serialized = global_values->vserialize();
            for (size_t source_index = 0; source_index < global_values->size(); ++source_index) {
                const std::string option_id = key + "#" + std::to_string(source_index);
                const ConfigOptionVectorBase* first_source = global_values;
                size_t first_index = source_index;
                std::string first_value = global_serialized[source_index];
                bool first = true;
                bool any_override = false;
                bool mixed = false;
                for (size_t entry_index = 0; entry_index < m_object_configs.size(); ++entry_index) {
                    const DynamicPrintConfig& local_config = shared_parameters ? local_configs[entry_index] :
                        m_object_configs[entry_index].second->get();
                    const auto* local = dynamic_cast<const ConfigOptionVectorBase*>(local_config.option(key));
                    const int local_index = shared_parameters ?
                        local_process_parameter_value_index(local_config, global_config, key, source_index) :
                        local != nullptr && source_index < local->size() && !local->is_nil(source_index) ? int(source_index) : -1;
                    const bool overridden = local_index >= 0;
                    any_override |= overridden;
                    const auto* inherited = shared_parameters ? dynamic_cast<const ConfigOptionVectorBase*>(
                        inherited_configs[entry_index].option(key)) : global_values;
                    const ConfigOptionVectorBase* effective = overridden ? local : inherited;
                    const size_t effective_index = overridden ? size_t(local_index) : source_index;
                    const std::vector<std::string> serialized = effective->vserialize();
                    const std::string& effective_value = serialized[effective_index];
                    if (first) {
                        first = false;
                        first_source = effective;
                        first_index = effective_index;
                        first_value = effective_value;
                    } else if (first_value != effective_value) {
                        mixed = true;
                    }
                }
                if (any_override)
                    m_all_keys.emplace_back(option_id);
                if (mixed)
                    m_null_keys.emplace_back(option_id);
                else if (!first)
                    target_values->set_at(first_source, source_index, first_index);
            }
        }

        // Mixed scalar switches must keep dependent controls available, e.g. when
        // only some selected objects enable support. Indexed variant keys retain
        // their per-row handling and must not enter the scalar fallback helper.
        m_config_manipulation.apply_null_fff_config(m_config, scalar_null_keys, m_object_configs);
        clear_no_tower_infill(*m_config);
        if (!config_has_enabled_prime_tower(*m_config))
            m_null_keys.erase(std::remove(m_null_keys.begin(), m_null_keys.end(), "flush_into_infill"), m_null_keys.end());
        update_process_extruder_switch(false);
        toggle_options();
        if (m_active_page)
            m_active_page->update_visibility(m_mode, true);
        update_dirty();
        TabPrint::reload_config();
        if (m_active_page)
            for (const std::string& key : m_null_keys)
                set_process_variant_field_value(m_active_page, key, boost::any());
        return;
    }
    if (!m_object_configs.empty()) {
        DynamicPrintConfig const & global_config= *m_config;
        DynamicPrintConfig const & local_config = m_object_configs.begin()->second->get();
        DynamicPrintConfig diff_config;
        std::vector<std::string> all_keys = local_config.keys(); // at least one has these keys
        std::vector<std::string> local_keys = intersect(m_keys, all_keys); // all equal on these keys
        if (m_object_configs.size() > 1) {
            std::vector<std::string> global_keys = m_keys; // all equal with global on these keys
            for (auto & config : m_object_configs) {
                auto equals = global_config.equal(config.second->get());
                global_keys = intersect(global_keys, equals);
                diff_config.apply_only(config.second->get(), substruct(config.second->keys(), equals));
                if (&config.second->get() == &local_config) continue;
                all_keys = concat(all_keys, config.second->keys());
                local_keys = intersect(local_keys, local_config.equal(config.second->get()));
            }
            all_keys = intersect(all_keys, m_keys);
            m_null_keys = substruct(substruct(all_keys, global_keys), local_keys);
            m_config->apply(diff_config);
        }
        m_all_keys = intersect(all_keys, m_keys);
        // except those than all equal on
        m_config->apply_only(local_config, local_keys);
        m_config_manipulation.apply_null_fff_config(m_config, m_null_keys, m_object_configs);

        if (m_type == Preset::Type::TYPE_PLATE) {
            // Reset m_config manually because there's no corresponding config in m_parent_tab->m_config
            for (auto plate_item : m_object_configs) {
                const DynamicPrintConfig& plate_config = plate_item.second->get();
                BedType plate_bed_type = (BedType)0;
                PrintSequence plate_print_seq = (PrintSequence)0;
                if (!plate_config.has("curr_bed_type")) {
                    // same as global
                    DynamicConfig& global_cfg = wxGetApp().preset_bundle->project_config;
                    if (global_cfg.has("curr_bed_type")) {
                        BedType global_bed_type = global_cfg.opt_enum<BedType>("curr_bed_type");
                        m_config->set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(global_bed_type));
                    }
                }
                const ConfigOptionEnum<LayerSeq>* first_layer_choice =
                    plate_config.option<ConfigOptionEnum<LayerSeq>>("first_layer_sequence_choice");
                if (first_layer_choice != nullptr) {
                    m_config->set_key_value("first_layer_sequence_choice",
                                            new ConfigOptionEnum<LayerSeq>(first_layer_choice->value));
                }
                else if (!plate_config.has("first_layer_print_sequence")) {
                    m_config->set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsAuto));
                }
                else {
                    replace(m_all_keys.begin(), m_all_keys.end(), std::string("first_layer_print_sequence"), std::string("first_layer_sequence_choice"));
                    m_config->set_key_value("first_layer_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
                }
                const ConfigOptionEnum<LayerSeq>* other_layers_choice =
                    plate_config.option<ConfigOptionEnum<LayerSeq>>("other_layers_sequence_choice");
                if (other_layers_choice != nullptr) {
                    m_config->set_key_value("other_layers_sequence_choice",
                                            new ConfigOptionEnum<LayerSeq>(other_layers_choice->value));
                }
                else if (!plate_config.has("other_layers_print_sequence")) {
                    m_config->set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsAuto));
                }
                else {
                    replace(m_all_keys.begin(), m_all_keys.end(), std::string("other_layers_print_sequence"), std::string("other_layers_sequence_choice"));
                    m_config->set_key_value("other_layers_sequence_choice", new ConfigOptionEnum<LayerSeq>(flsCutomize));
                }
                notify_changed(plate_item.first);
            }
        }

    }
    toggle_options();
    if (m_active_page)
        m_active_page->update_visibility(m_mode, true); // for taggle line
    update_dirty();
    TabPrint::reload_config();
    //update();
    if (!m_null_keys.empty()) {
        if (m_active_page) {
            for (auto k : m_null_keys) {
                auto f = m_active_page->get_field(k);
                if (f)
                    f->set_value(boost::any(), false);
            }
        }
    }
}

void TabPrintModel::reset_model_config()
{
    if (m_object_configs.empty()) return;
    BOOST_LOG_TRIVIAL(warning) << "[TabPrintModel::reset_model_config] this=" << this << ", objects=" << m_object_configs.size();
    wxGetApp().plater()->take_snapshot(std::string("Reset Options"));
    for (auto config : m_object_configs) {
        auto rmkeys = intersect(m_keys, config.second->keys());
        for (auto& k : rmkeys) {
            config.second->erase(k);
        }
        if (has_nozzle_type_parameters(*m_config)) {
            DynamicPrintConfig remaining = config.second->get();
            clear_unused_local_process_parameter_identity(remaining);
            config.second->assign_config(std::move(remaining));
        }
        BOOST_LOG_TRIVIAL(warning) << "[TabPrintModel::reset_model_config] erased keys for obj=" << config.first << ", cfg_ptr=" << config.second;
        notify_config_changed(config.first, config.second);
    }
    update_model_config();
    wxGetApp().mainframe->on_config_changed(m_config);
    wxGetApp().params_panel()->notify_object_config_changed();
}

bool TabPrintModel::has_key(std::string const& key)
{
    return std::find(m_keys.begin(), m_keys.end(), key) != m_keys.end();
}

boost::any TabPrintModel::value(std::string const& key) 
{ 
    boost::any res;
    if (key == "support_type")
    {
        res = m_config->opt_enum<SupportType>(key);
    } 
    else if (key == "enable_support")
    {
        res = m_config->opt_bool(key);
    }

    return res;
}
 
void TabPrintModel::activate_selected_page(std::function<void()> throw_if_canceled)
{
    TabPrint::activate_selected_page(throw_if_canceled);
    if (m_active_page) {
        for (const std::string& key : m_null_keys)
            set_process_variant_field_value(m_active_page, key, boost::any());
    }
}

bool TabPrintModel::apply_no_tower_model_change_to_objects(const std::string& key, bool enabled)
{
    if (m_type != Preset::TYPE_MODEL || m_object_configs.empty())
        return false;

    DynamicPrintConfig parent = *m_parent_tab->m_config;
    if (auto* plate = wxGetApp().plater()->get_partplate_list().get_curr_plate())
        parent.apply(*plate->config());
    const auto& system_process = prime_tower_system_config(m_preset_bundle->prints);
    for (const auto& entry : m_object_configs)
        apply_no_tower_model_object_change(*entry.second, parent, key, enabled, system_process);
    update_model_config();
    return true;
}

bool TabPrintModel::double_wall_color_parameter_changed(const std::string& key, const DynamicPrintConfig& candidate,
                                                        const std::vector<size_t>& source_indices) const
{
    if (m_back_to_sys) {
        // Reset removes overrides. Compare each real owner with its inherited
        // value, including nullable nozzle slots, rather than the UI aggregate.
        const ConfigOption* global = m_preset_bundle->prints.get_edited_preset().config.option(key);
        for (const auto& owner : m_object_configs) {
            const ConfigOption* local = owner.second->option(key);
            if (local == nullptr)
                continue;
            const ConfigOption* inherited = global;
            if (m_parent_tab == wxGetApp().get_model_tab()) {
                if (const ModelObject* object = zaa_owner_model_object(owner.first)) {
                    if (const ConfigOption* parent_option = object->config.option(key))
                        inherited = parent_option;
                }
            }
            if (source_indices.empty()) {
                if (inherited != nullptr && *local != *inherited)
                    return true;
                continue;
            }
            const auto* local_values = dynamic_cast<const ConfigOptionVectorBase*>(local);
            const auto* inherited_values = dynamic_cast<const ConfigOptionVectorBase*>(inherited);
            const auto* global_values = dynamic_cast<const ConfigOptionVectorBase*>(global);
            if (local_values == nullptr || inherited_values == nullptr || global_values == nullptr)
                continue;
            const std::vector<std::string> local_serialized = local_values->vserialize();
            for (size_t index : source_indices) {
                if (index >= local_values->size() || local_values->is_nil(index))
                    continue;
                const auto* source = index < inherited_values->size() && !inherited_values->is_nil(index)
                    ? inherited_values : global_values;
                const std::vector<std::string> inherited_serialized = source->vserialize();
                if (index < inherited_serialized.size() && local_serialized[index] != inherited_serialized[index])
                    return true;
            }
        }
        return false;
    }

    if (TabPrint::double_wall_color_parameter_changed(key, candidate, source_indices) ||
        std::find(m_null_keys.begin(), m_null_keys.end(), key) != m_null_keys.end())
        return true;
    for (size_t index : source_indices) {
        const std::string indexed_key = key + "#" + std::to_string(index);
        if (std::find(m_null_keys.begin(), m_null_keys.end(), indexed_key) != m_null_keys.end())
            return true;
    }
    return false;
}

void TabPrintModel::restore_double_wall_color_parameter()
{
    m_back_to_sys = false;
    update_model_config();
}

void TabPrintModel::on_value_change(const std::string& opt_key, const boost::any& value)
{
    if (is_nozzle_type_auto_field(opt_key))
        return;
    const auto [base_key, requested_index] = split_process_variant_option_id(opt_key);
    const ZaaUiReentryAction zaa_reentry_action = has_key(base_key) ?
        zaa_ui_reentry_action(base_key, *m_config, ZaaUiChangeScope::Object) :
        ZaaUiReentryAction::ProcessNormally;
    if (zaa_reentry_action == ZaaUiReentryAction::SuppressEcho)
        return;
    if (zaa_reentry_action == ZaaUiReentryAction::RejectCompetingEnable) {
        // Field::on_change has already written the detached aggregate. Let the
        // active central transaction reject it, then rebuild from real owners.
        const ZaaUiNormalizationRequest request {base_key, ZaaUiChangeScope::Object, true};
        wxGetApp().plater()->apply_zaa_ui_normalization(
            request, {}, m_config, false, nullptr, true);
        m_back_to_sys = false;
        update_model_config();
        return;
    }
    if (m_config_manipulation.is_applying()) {
        TabPrint::on_value_change(opt_key, value);
        return;
    }
    if (!has_key(base_key))
        return;

    auto* tab_option = dynamic_cast<ConfigOptionVectorBase*>(m_config->option(base_key, false));
    ProcessVariantTabState& state = process_variant_state(this);
    int group_index = m_process_variant_selection;
    const bool common_parameter = has_nozzle_type_parameters(*m_config) &&
        nozzle_type_parameter_storage(NozzleParameterTable::Process, base_key) == NozzleTypeParameterStorage::Common;
    if (requested_index >= 0 && tab_option != nullptr) {
        group_index = -1;
        for (size_t index = 0; index < state.groups.size(); ++index) {
            const std::vector<size_t> indices = process_variant_group_source_indices(
                *m_config, state.groups[index], tab_option->size());
            if (std::find(indices.begin(), indices.end(), size_t(requested_index)) != indices.end()) {
                group_index = int(index);
                break;
            }
        }
    }
    const bool shared_parameters = m_type == Preset::TYPE_MODEL &&
        has_nozzle_type_parameters(*m_config);
    const bool variant_option = !common_parameter && is_process_variant_option(base_key) && tab_option != nullptr &&
        group_index >= 0 && group_index < int(state.groups.size());
    if (shared_parameters && !common_parameter && is_process_variant_option(base_key) && !variant_option) {
        m_back_to_sys = false;
        update_model_config();
        return;
    }
    std::vector<size_t> source_indices;
    size_t representative_index = 0;
    if (variant_option) {
        const ProcessVariantGroup& group = state.groups[size_t(group_index)];
        representative_index = requested_index >= 0 ? size_t(requested_index) :
            (group.config_indices.empty() ? 0 : size_t(std::max(0, group.config_indices.front())));
        if (representative_index >= tab_option->size())
            representative_index = 0;
        source_indices = process_variant_group_source_indices(*m_config, group, tab_option->size());
        if (shared_parameters && m_back_to_sys && requested_index < 0) {
            source_indices.clear();
            for (const ProcessVariantGroup& visible_group : state.groups) {
                const auto indices = process_variant_group_source_indices(*m_config, visible_group, tab_option->size());
                source_indices.insert(source_indices.end(), indices.begin(), indices.end());
            }
            sort_remove_duplicates(source_indices);
        }
    }

    std::vector<DynamicPrintConfig> pending_shared_configs;
    if (shared_parameters && variant_option) {
        try {
            pending_shared_configs.reserve(m_object_configs.size());
            for (const auto& entry : m_object_configs)
                pending_shared_configs.emplace_back(edited_local_process_parameter(
                    entry.second->get(), *m_config, base_key, source_indices, m_back_to_sys));
        } catch (const ConfigurationError& error) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << error.what();
            m_back_to_sys = false;
            update_model_config();
            MessageDialog dialog(m_parent, wxString::FromUTF8(error.what()), _L("Error"), wxOK | wxICON_ERROR);
            dialog.ShowModal();
            return;
        }
    }

    bool changed_feature_rejected = false;
    bool changed_feature_enabled = false;
    bool normalized_zaa = false;
    bool mutex_prechecked = false;
    if (zaa_ui_changed_feature_enabled(base_key, *m_config, changed_feature_enabled)) {
        mutex_prechecked = true;
        ModelObjectPtrs scoped_objects;
        for (const auto& config : m_object_configs)
            zaa_append_unique_object(scoped_objects, zaa_owner_model_object(config.first));
        const ZaaUiNormalizationRequest request { base_key, ZaaUiChangeScope::Object, changed_feature_enabled };
        normalized_zaa = wxGetApp().plater()->apply_zaa_ui_normalization(
            request, scoped_objects, m_config, false, &changed_feature_rejected);
    }
    if (changed_feature_rejected) {
        // No object override was written yet, so rebuilding the tab preserves
        // the previous explicit/inherited state exactly.
        m_back_to_sys = false;
        update_model_config();
        return;
    }
    // A successful normalization already owns the undo snapshot. If there was
    // no conflict, capture the ordinary option edit immediately before writing
    // the real ModelConfig entries.
    if (!normalized_zaa && !m_object_configs.empty())
        wxGetApp().plater()->take_snapshot((boost::format("Change Option %s") % base_key).str());

    // always add object config
    const bool set = true;
    if (!variant_option) {
        auto inull = std::find(m_null_keys.begin(), m_null_keys.end(), base_key);
        if (m_back_to_sys) {
            for (auto config : m_object_configs)
                config.second->erase(base_key);
            m_all_keys.erase(std::remove(m_all_keys.begin(), m_all_keys.end(), base_key), m_all_keys.end());
        } else if (set) {
            for (auto config : m_object_configs)
                config.second->apply_only(*m_config, {base_key});
            m_all_keys = concat(m_all_keys, {base_key});
        }
        if (inull != m_null_keys.end())
            m_null_keys.erase(inull);
    } else if (shared_parameters) {
        for (size_t index = 0; index < m_object_configs.size(); ++index)
            m_object_configs[index].second->assign_config(std::move(pending_shared_configs[index]));
        for (size_t source_index : source_indices) {
            const std::string option_id = base_key + "#" + std::to_string(source_index);
            if (m_back_to_sys)
                m_all_keys.erase(std::remove(m_all_keys.begin(), m_all_keys.end(), option_id), m_all_keys.end());
            else
                m_all_keys = concat(m_all_keys, {option_id});
            m_null_keys.erase(std::remove(m_null_keys.begin(), m_null_keys.end(), option_id), m_null_keys.end());
        }
    } else {
        for (size_t source_index : source_indices)
            if (!m_back_to_sys)
                tab_option->set_at(tab_option, source_index, representative_index);
        for (auto config : m_object_configs) {
            const auto* old_option = dynamic_cast<const ConfigOptionVectorBase*>(
                config.second->option(base_key));
            std::unique_ptr<ConfigOption> sparse_option = clone_sparse_process_variant_option(
                old_option, tab_option->type(), tab_option->size());
            auto* sparse_values = dynamic_cast<ConfigOptionVectorBase*>(sparse_option.get());
            if (sparse_values == nullptr)
                continue;
            std::unique_ptr<ConfigOption> nil_option = new_nil_process_variant_option(tab_option->type(), 1);
            for (size_t source_index : source_indices) {
                const std::string option_id = base_key + "#" + std::to_string(source_index);
                if (m_back_to_sys) {
                    sparse_values->set_at(nil_option.get(), source_index, 0);
                    m_all_keys.erase(std::remove(m_all_keys.begin(), m_all_keys.end(), option_id), m_all_keys.end());
                } else {
                    sparse_values->set_at(tab_option, source_index, representative_index);
                    m_all_keys = concat(m_all_keys, {option_id});
                }
                m_null_keys.erase(std::remove(m_null_keys.begin(), m_null_keys.end(), option_id), m_null_keys.end());
            }
            if (sparse_values->is_nil())
                config.second->erase(base_key);
            else
                config.second->set_key_value(base_key, sparse_option.release());
        }
    }
    if (m_back_to_sys || set) update_changed_ui();
    m_back_to_sys = false;

    changed_feature_enabled = false;
    if (!mutex_prechecked && zaa_ui_changed_feature_enabled(base_key, *m_config, changed_feature_enabled)) {
        ModelObjectPtrs scoped_objects;
        for (const auto& config : m_object_configs)
            zaa_append_unique_object(scoped_objects, zaa_owner_model_object(config.first));
        const ZaaUiNormalizationRequest request { base_key, ZaaUiChangeScope::Object, changed_feature_enabled };
        normalized_zaa = wxGetApp().plater()->apply_zaa_ui_normalization(request, scoped_objects, m_config,
                                                                         !m_object_configs.empty());
    }

    // Object/Plate losers may have been normalized in another config domain.
    // Rebuild the aggregate only after committing this object's winning value,
    // but before downstream validation reads the effective configuration.
    if (normalized_zaa || shared_parameters)
        update_model_config();
    TabPrint::on_value_change(opt_key, value);
    for (auto config : m_object_configs) {
        config.second->touch();
        notify_config_changed(config.first, config.second);
    }
    wxGetApp().params_panel()->notify_object_config_changed();
    if (is_double_wall_color_parameter(base_key) && !m_double_wall_color_refresh_pending) {
        m_double_wall_color_refresh_pending = true;
        CallAfter([this] {
            m_double_wall_color_refresh_pending = false;
            if (Plater* plater = wxGetApp().plater())
                plater->sidebar().update_mixed_filament_panel(true);
        });
    }
}

void TabPrintModel::reload_config()
{
    TabPrint::reload_config();
    auto keys = m_config_manipulation.applying_keys();
    bool super_changed = false;
    for (auto & k : keys) {
        if (has_key(k)) {
            auto* tab_option = dynamic_cast<ConfigOptionVectorBase*>(m_config->option(k, false));
            ProcessVariantTabState& state = process_variant_state(this);
            const bool variant_option = is_process_variant_option(k) && tab_option != nullptr &&
                m_process_variant_selection >= 0 && m_process_variant_selection < int(state.groups.size());
            if (variant_option) {
                const ProcessVariantGroup& group = state.groups[size_t(m_process_variant_selection)];
                size_t representative_index = group.config_indices.empty()
                    ? 0 : size_t(std::max(0, group.config_indices.front()));
                if (representative_index >= tab_option->size())
                    representative_index = 0;
                const std::vector<size_t> source_indices =
                    process_variant_group_source_indices(*m_config, group, tab_option->size());
                if (has_nozzle_type_parameters(*m_config)) {
                    std::vector<DynamicPrintConfig> pending_configs;
                    try {
                        pending_configs.reserve(m_object_configs.size());
                        for (const auto& entry : m_object_configs)
                            pending_configs.emplace_back(edited_local_process_parameter(
                                entry.second->get(), *m_config, k, source_indices, false));
                    } catch (const ConfigurationError& error) {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << error.what();
                        continue;
                    }
                    for (size_t index = 0; index < m_object_configs.size(); ++index)
                        m_object_configs[index].second->assign_config(std::move(pending_configs[index]));
                    for (size_t source_index : source_indices) {
                        const std::string option_id = k + "#" + std::to_string(source_index);
                        m_all_keys = concat(m_all_keys, {option_id});
                        m_null_keys.erase(std::remove(m_null_keys.begin(), m_null_keys.end(), option_id), m_null_keys.end());
                    }
                    continue;
                }
                for (size_t source_index : source_indices)
                    tab_option->set_at(tab_option, source_index, representative_index);

                for (auto config : m_object_configs) {
                    const auto* old_option = dynamic_cast<const ConfigOptionVectorBase*>(
                        config.second->option(k));
                    std::unique_ptr<ConfigOption> sparse_option = clone_sparse_process_variant_option(
                        old_option, tab_option->type(), tab_option->size());
                    auto* sparse_values = dynamic_cast<ConfigOptionVectorBase*>(sparse_option.get());
                    if (sparse_values == nullptr)
                        continue;
                    for (size_t source_index : source_indices)
                        sparse_values->set_at(tab_option, source_index, representative_index);
                    config.second->set_key_value(k, sparse_option.release());
                }
                for (size_t source_index : source_indices) {
                    const std::string option_id = k + "#" + std::to_string(source_index);
                    m_all_keys = concat(m_all_keys, {option_id});
                    m_null_keys.erase(
                        std::remove(m_null_keys.begin(), m_null_keys.end(), option_id),
                        m_null_keys.end());
                }
                continue;
            }

            auto inull = std::find(m_null_keys.begin(), m_null_keys.end(), k);
            const bool is_color_penetration =
                k == "top_color_penetration_layers" ||
                k == "bottom_color_penetration_layers";
            if (is_color_penetration && is_nozzle_type_auto_field(k))
                continue;
            bool set = is_color_penetration ||
                       *m_config->option(k) != *m_prints.get_selected_preset().config.option(k) ||
                       inull != m_null_keys.end();
            if (set) {
                for (auto config : m_object_configs)
                    config.second->apply_only(*m_config, {k});
                m_all_keys = concat(m_all_keys, {k});
            }
            if (inull != m_null_keys.end()) m_null_keys.erase(inull);
        } else {
            m_parent_tab->m_config->apply_only(*m_config, {k});
            super_changed = true;
        }
    }
    if (super_changed) {
        m_parent_tab->update_dirty();
        m_parent_tab->reload_config();
        m_parent_tab->update();
    }
}

void TabPrintModel::update_custom_dirty()
{
    for (auto k : m_null_keys) m_options_list[k] = 0;
    for (auto k : m_all_keys) m_options_list[k] &= ~osSystemValue;
}

//BBS: GUI refactor
TabPrintPlate::TabPrintPlate(ParamsPanel* parent) :
    TabPrintModel(parent, plate_keys)
{
    m_parent_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
    m_type = Preset::TYPE_PLATE;
    m_keys = concat(m_keys, plate_keys);
}

void TabPrintPlate::build()
{
    m_tabctrl->Hide();
    m_presets = &m_prints;
    load_initial_data();

    m_config->option("curr_bed_type", true);
    if (m_preset_bundle->project_config.has("curr_bed_type")) {
        BedType global_bed_type = m_preset_bundle->project_config.opt_enum<BedType>("curr_bed_type");
        global_bed_type = BedType(global_bed_type - 1);
        m_config->set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(global_bed_type));
    }
    m_config->option("first_layer_sequence_choice", true);
    m_config->option("first_layer_print_sequence", true);
    m_config->option("other_layers_print_sequence", true);
    m_config->option("other_layers_sequence_choice", true);

    auto page = add_options_page(L("Plate Settings"), "empty");
    auto optgroup = page->new_optgroup("");
    optgroup->append_single_option_line("curr_bed_type");
    optgroup->append_single_option_line("print_sequence");
    optgroup->append_single_option_line("spiral_mode");
    optgroup->append_single_option_line("first_layer_sequence_choice");
    optgroup->append_single_option_line("other_layers_sequence_choice");

    for (auto& line : const_cast<std::vector<Line>&>(optgroup->get_lines())) {
        line.undo_to_sys = true;
    }
    optgroup->have_sys_config = [this] { m_back_to_sys = true; return true; };
}

void TabPrintPlate::sync_detached_configs_from_plates()
{
    for (const auto& plate_item : m_object_configs) {
        PartPlate* plate = dynamic_cast<PartPlate*>(plate_item.first);
        if (plate != nullptr && plate->config() != nullptr && plate_item.second != nullptr)
            plate_item.second->assign_config(*plate->config());
    }
    update_model_config();
}

bool TabPrintPlate::prepare_spiral_mode_transition(bool as_global, bool spiral_mode,
                                                    const std::string& snapshot_name,
                                                    bool& snapshot_taken)
{
    snapshot_taken = false;
    DynamicPrintConfig* global_config = &wxGetApp().preset_bundle->prints.get_edited_preset().config;
    const bool global_value = global_config->has("spiral_mode") && global_config->opt_bool("spiral_mode");

    bool has_enabling_transition = false;
    ModelObjectPtrs scoped_objects;
    for (const auto& plate_item : m_object_configs) {
        PartPlate* plate = dynamic_cast<PartPlate*>(plate_item.first);
        if (plate == nullptr || plate->config() == nullptr)
            continue;
        const DynamicPrintConfig& plate_config = *plate->config();
        const bool has_before_override = plate_config.has("spiral_mode");
        const bool before_override = has_before_override && plate_config.opt_bool("spiral_mode");
        const PlateSpiralModeTransition transition = plan_plate_spiral_mode_transition(
            has_before_override, before_override, !as_global, spiral_mode, global_value);
        if (!transition.enables_spiral())
            continue;

        has_enabling_transition = true;
        for (ModelObject* object : plate->get_objects_on_this_plate())
            zaa_append_unique_object(scoped_objects, object);
    }
    if (!has_enabling_transition)
        return true;

    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        return false;

    const ZaaUiNormalizationRequest request {"spiral_mode", ZaaUiChangeScope::Plate, true};
    DynamicPrintConfig requested_config = *m_config;
    if (as_global)
        requested_config.erase("spiral_mode");
    else
        requested_config.set_key_value("spiral_mode", new ConfigOptionBool(spiral_mode));

    bool conflict_unresolvable = false;
    const wxString conflict_message = plater->get_zaa_ui_conflict_message(
        request, scoped_objects, &requested_config, &conflict_unresolvable);
    if (conflict_unresolvable) {
        bool rejected = false;
        plater->apply_zaa_ui_normalization(
            request, scoped_objects, &requested_config, false, &rejected, true);
        return false;
    }

    if (show_spiral_mode_settings_dialog(false, conflict_message) != wxID_YES)
        return false;

    if (!m_object_configs.empty()) {
        plater->take_snapshot(snapshot_name);
        snapshot_taken = true;
    }
    bool rejected = false;
    plater->apply_zaa_ui_normalization(
        request, scoped_objects, &requested_config, snapshot_taken, &rejected, true);
    return !rejected;
}

void TabPrintPlate::reset_model_config()
{
    if (m_object_configs.empty())
        return;

    bool snapshot_taken = false;
    if (!prepare_spiral_mode_transition(true, false, "Reset Options", snapshot_taken)) {
        m_back_to_sys = false;
        update_model_config();
        return;
    }
    if (!snapshot_taken)
        wxGetApp().plater()->take_snapshot(std::string("Reset Options"));

    for (auto plate_item : m_object_configs) {
        auto plate = dynamic_cast<PartPlate*>(plate_item.first);
        plate->set_spiral_vase_mode(false, true, true);
        auto rmkeys = intersect(m_keys, plate_item.second->keys());
        for (auto& k : rmkeys)
            plate_item.second->erase(k);
        plate->reset_bed_type();
        plate->set_print_seq(PrintSequence::ByDefault);
        plate->config()->erase("first_layer_sequence_choice");
        plate->config()->erase("other_layers_sequence_choice");
        plate->set_first_layer_print_sequence({});
        plate->set_other_layers_print_sequence({});
        notify_changed(plate_item.first);
    }
    sync_detached_configs_from_plates();
    wxGetApp().mainframe->on_config_changed(m_config);
}

void TabPrintPlate::on_value_change(const std::string& opt_key, const boost::any& value)
{
    auto k = opt_key;
    const bool is_layer_sequence = k == "first_layer_sequence_choice" || k == "other_layers_sequence_choice";
    const ZaaUiReentryAction zaa_reentry_action = has_key(k) ?
        zaa_ui_reentry_action(k, *m_config, ZaaUiChangeScope::Plate) :
        ZaaUiReentryAction::ProcessNormally;
    if (zaa_reentry_action == ZaaUiReentryAction::SuppressEcho)
        return;
    if (zaa_reentry_action == ZaaUiReentryAction::RejectCompetingEnable) {
        // Do not let a nested callback create an explicit Plate override after
        // the outer transaction planned only to disable inherited Spiral mode.
        const ZaaUiNormalizationRequest request {k, ZaaUiChangeScope::Plate, true};
        wxGetApp().plater()->apply_zaa_ui_normalization(
            request, {}, m_config, false, nullptr, true);
        m_back_to_sys = false;
        update_model_config();
        return;
    }
    if (m_config_manipulation.is_applying())
        return;
    if (!has_key(k))
        return;

    const std::string snapshot_name = (boost::format("Change Option %s") % k).str();
    bool snapshot_taken = false;
    if (k == "spiral_mode" &&
        !prepare_spiral_mode_transition(m_back_to_sys, m_config->opt_bool("spiral_mode"),
                                        snapshot_name, snapshot_taken)) {
        m_back_to_sys = false;
        update_model_config();
        return;
    }
    if (!snapshot_taken && !m_object_configs.empty())
        wxGetApp().plater()->take_snapshot(snapshot_name);

    bool set = true;
    if (m_back_to_sys) {
        for (auto plate_item : m_object_configs) {
            auto plate = dynamic_cast<PartPlate*>(plate_item.first);
            // Commit the real Plate transition before erasing the detached UI
            // copy; otherwise an explicit false override is lost before the
            // false-to-inherited-true transition can be recognized.
            if (k == "spiral_mode") {
                if (plate->set_spiral_vase_mode(false, true, true))
                    plate_item.second->erase(k);
            } else {
                plate_item.second->erase(k);
            }
            if (k == "curr_bed_type")
                plate->reset_bed_type();
            if (k == "print_sequence")
                plate->set_print_seq(PrintSequence::ByDefault);
            if (is_layer_sequence)
                plate->config()->erase(k);
            if (k == "first_layer_sequence_choice")
                plate->set_first_layer_print_sequence({});
            if (k == "other_layers_sequence_choice")
                plate->set_other_layers_print_sequence({});
        }
        m_all_keys.erase(std::remove(m_all_keys.begin(), m_all_keys.end(), k), m_all_keys.end());
    }
    else if (set) {
        for (auto plate_item : m_object_configs) {
            // The vase setter must inspect the previous state before applying the new value.
            if (k != "spiral_mode")
                plate_item.second->apply_only(*m_config, { k });
            auto plate = dynamic_cast<PartPlate*>(plate_item.first);
            BedType bed_type;
            PrintSequence print_seq;
            LayerSeq first_layer_seq_choice;
            LayerSeq other_layer_seq_choice;
            if (k == "curr_bed_type") {
                bed_type = m_config->opt_enum<BedType>("curr_bed_type");
                plate->set_bed_type(BedType(bed_type));
            }
            if (k == "print_sequence") {
                print_seq = m_config->opt_enum<PrintSequence>("print_sequence");
                plate->set_print_seq(print_seq);
            }
            // The sidebar edits a detached ModelConfig. Commit the mode to the
            // real plate before changing its sequence or posting the dialog event.
            if (is_layer_sequence) {
                if (m_config->opt_enum<LayerSeq>(k) == LayerSeq::flsAuto)
                    plate->config()->erase(k);
                else
                    plate->config()->apply_only(*m_config, { k });
            }
            if (k == "first_layer_sequence_choice") {
                first_layer_seq_choice = m_config->opt_enum<LayerSeq>("first_layer_sequence_choice");
                if (first_layer_seq_choice == LayerSeq::flsAuto) {
                    plate->set_first_layer_print_sequence({});
                }
                else if (first_layer_seq_choice == LayerSeq::flsGraySafe) {
                    plate->set_first_layer_print_sequence({});
                }
                else if (first_layer_seq_choice == LayerSeq::flsCutomize) {
                    const DynamicPrintConfig& plate_config = *plate->config();
                    if (!plate_config.has("first_layer_print_sequence")) {
                        std::vector<int> initial_sequence;
                        const size_t total_filaments =
                            wxGetApp().preset_bundle->filament_presets.size() +
                            wxGetApp().preset_bundle->mixed_filaments.virtual_count();
                        initial_sequence.reserve(total_filaments);
                        for (size_t i = 0; i < total_filaments; i++) {
                            initial_sequence.push_back(int(i + 1));
                        }
                        plate->set_first_layer_print_sequence(initial_sequence);
                    }
                    wxCommandEvent evt(EVT_OPEN_PLATESETTINGSDIALOG);
                    evt.SetInt(plate->get_index());
                    evt.SetString("only_layer_sequence");
                    evt.SetEventObject(wxGetApp().plater());
                    wxPostEvent(wxGetApp().plater(), evt);
                }
            }
            if (k == "other_layers_sequence_choice") {
                other_layer_seq_choice = m_config->opt_enum<LayerSeq>("other_layers_sequence_choice");
                if (other_layer_seq_choice == LayerSeq::flsAuto) {
                    plate->set_other_layers_print_sequence({});
                }
                else if (other_layer_seq_choice == LayerSeq::flsGraySafe) {
                    plate->set_other_layers_print_sequence({});
                }
                else if (other_layer_seq_choice == LayerSeq::flsCutomize) {
                    const DynamicPrintConfig& plate_config = *plate->config();
                    if (!plate_config.has("other_layers_print_sequence")) {
                        std::vector<int> initial_sequence;
                        const size_t total_filaments =
                            wxGetApp().preset_bundle->filament_presets.size() +
                            wxGetApp().preset_bundle->mixed_filaments.virtual_count();
                        initial_sequence.reserve(total_filaments);
                        for (size_t i = 0; i < total_filaments; i++) {
                            initial_sequence.push_back(int(i + 1));
                        }
                        std::vector<LayerPrintSequence> initial_layer_sequence{ std::make_pair(std::make_pair(2, INT_MAX-1), initial_sequence) };
                        plate->set_other_layers_print_sequence(initial_layer_sequence);
                    }
                    wxCommandEvent evt(EVT_OPEN_PLATESETTINGSDIALOG);
                    evt.SetInt(plate->get_index());
                    evt.SetString("only_layer_sequence");
                    evt.SetEventObject(wxGetApp().plater());
                    wxPostEvent(wxGetApp().plater(), evt);
                }
            }
            if (k == "spiral_mode") {
                plate->set_spiral_vase_mode(m_config->opt_bool("spiral_mode"), false, true);
                // GUI_ObjectSettings supplies a detached ModelConfig copy for the Plate tab.
                // Synchronize it only after the existing vase confirmation has succeeded.
                plate_item.second->apply_only(*m_config, { k });
            }
        }
        m_all_keys = concat(m_all_keys, { k });
    }
    // Refresh both the mode and sequence payload, including keys removed by
    // Auto/Gray safe/reset, so stale sidebar data cannot override the plate.
    if (is_layer_sequence)
        sync_detached_configs_from_plates();
    else if (k == "spiral_mode")
        update_model_config();
    if (m_back_to_sys || set) update_changed_ui();
    m_back_to_sys = false;


    for (auto plate_item : m_object_configs) {
        plate_item.second->touch();
        notify_changed(plate_item.first);
    }

    wxGetApp().params_panel()->notify_object_config_changed();
    update();
}

void TabPrintPlate::notify_changed(ObjectBase* object)
{
    auto plate = dynamic_cast<PartPlate*>(object);
    auto objects_list = wxGetApp().obj_list();
    wxDataViewItemArray items;
    objects_list->GetSelections(items);
    for (auto item : items) {
        if (objects_list->GetModel()->GetItemType(item) == itPlate) {
            ObjectDataViewModelNode* node = static_cast<ObjectDataViewModelNode*>(item.GetID());
            if (node) 
                node->set_action_icon(!m_all_keys.empty());
        }
    }
}

void TabPrintPlate::update_custom_dirty()
{
    for (auto k : m_null_keys) 
        m_options_list[k] = 0;
    for (auto k : m_all_keys) {
        if (k == "first_layer_sequence_choice" || k == "other_layers_sequence_choice") {
            // Auto is the default even in older projects which stored it
            // explicitly. Each row's reset state is independent of the other.
            if (std::find(m_null_keys.begin(), m_null_keys.end(), k) == m_null_keys.end())
                m_options_list[k] = m_config->opt_enum<LayerSeq>(k) == LayerSeq::flsAuto
                    ? osInitValue | osSystemValue : 0;
            continue;
        }
        if (k == "curr_bed_type") {
            DynamicConfig& global_cfg = wxGetApp().preset_bundle->project_config;
            if (global_cfg.has("curr_bed_type")) {
                BedType global_bed_type = global_cfg.opt_enum<BedType>("curr_bed_type");
                if (m_config->opt_enum<BedType>("curr_bed_type") != global_bed_type) {
                    m_options_list[k] &= ~osInitValue;
                }
            }
        }
        m_options_list[k] &= ~osSystemValue;
    }
}

TabPrintObject::TabPrintObject(ParamsPanel* parent) :
    TabPrintModel(parent, concat(PrintObjectConfig().keys(), PrintRegionConfig().keys()))
{
    m_parent_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
}

void TabPrintObject::notify_changed(ObjectBase * object)
{
    auto obj = dynamic_cast<ModelObject*>(object);
    wxGetApp().obj_list()->object_config_options_changed({obj, nullptr});
}

//BBS: GUI refactor

TabPrintPart::TabPrintPart(ParamsPanel* parent) :
    TabPrintModel(parent, PrintRegionConfig().keys())
{
    m_parent_tab = wxGetApp().get_model_tab();
}

void TabPrintPart::notify_changed(ObjectBase * object)
{
    auto vol = dynamic_cast<ModelVolume*>(object);
    wxGetApp().obj_list()->object_config_options_changed({vol->get_object(), vol});
}

static std::string layer_height = "layer_height";
TabPrintLayer::TabPrintLayer(ParamsPanel* parent) :
    TabPrintModel(parent, concat({ layer_height }, PrintRegionConfig().keys()))
{
    m_parent_tab = wxGetApp().get_model_tab();
}

void TabPrintLayer::set_layer_configs(
    const std::vector<std::pair<ModelObject*, ModelConfig*>>& layer_configs)
{
    ModelConfigEntries entries;
    entries.reserve(layer_configs.size());
    for (const auto& layer_config : layer_configs)
        entries.emplace_back(static_cast<ObjectBase*>(layer_config.first), layer_config.second);
    set_model_config_entries(std::move(entries));
}

void TabPrintLayer::notify_changed(ObjectBase * object)
{
    for (const auto& config : m_object_configs)
        if (config.first == object)
            notify_config_changed(config.first, config.second);
}

void TabPrintLayer::notify_config_changed(ObjectBase* object, ModelConfig* config)
{
    if (object == nullptr || config == nullptr)
        return;
    if (!config->has(layer_height)) {
        const ConfigOption* option = m_parent_tab->get_config()->option(layer_height);
        config->set_key_value(layer_height, option->clone());
    }

    auto* objects_list = wxGetApp().obj_list();
    auto* objects_model = objects_list->GetModel();
    wxDataViewItemArray items;
    objects_list->GetSelections(items);
    for (const wxDataViewItem& item : items) {
        if (objects_model->GetItemType(item) != itLayer)
            continue;
        const int object_id = objects_model->GetObjectIdByItem(item);
        if (object_id < 0 || size_t(object_id) >= wxGetApp().model().objects.size() ||
            wxGetApp().model().objects[size_t(object_id)] != object)
            continue;
        const t_layer_height_range range = objects_model->GetLayerRangeByItem(item);
        const auto range_it = wxGetApp().model().objects[size_t(object_id)]->layer_config_ranges.find(range);
        if (range_it != wxGetApp().model().objects[size_t(object_id)]->layer_config_ranges.end() &&
            &range_it->second == config)
            objects_list->add_settings_item(item, &config->get());
    }
}

void TabPrintLayer::update_custom_dirty()
{
    for (auto k : m_null_keys) m_options_list[k] = 0;
    for (auto k : m_all_keys) m_options_list[k] &= ~osSystemValue;

    auto option = m_parent_tab->get_config()->option(layer_height);
    for (auto config : m_object_configs) {
        if (!config.second->has(layer_height)) {
            config.second->set_key_value(layer_height, option->clone());
            m_options_list[layer_height] = osInitValue | osSystemValue;
        }
        else if (config.second->opt_float(layer_height) == option->getFloat())
            m_options_list[layer_height] = osInitValue | osSystemValue;
    }
}

bool Tab::validate_custom_gcode(const wxString& title, const std::string& gcode)
{
    std::vector<std::string> tags;
    bool invalid = GCodeProcessor::contains_reserved_tags(gcode, 5, tags);
    if (invalid) {
        std::string lines = ":\n";
        for (const std::string& keyword : tags)
            lines += ";" + keyword + "\n";
        wxString reports = format_wxstr(
            _L_PLURAL("Following line %s contains reserved keywords.\nPlease remove it, or will beat G-code visualization and printing time estimation.",
                      "Following lines %s contain reserved keywords.\nPlease remove them, or will beat G-code visualization and printing time estimation.",
                      tags.size()),
            lines);
        //wxMessageDialog dialog(wxGetApp().mainframe, reports, _L("Found reserved keywords in") + " " + _(title), wxICON_WARNING | wxOK);
        MessageDialog dialog(wxGetApp().mainframe, reports, _L("Reserved keywords found") + " " + _(title), wxICON_WARNING | wxOK);
        dialog.ShowModal();
    }
    return !invalid;
}

static void validate_custom_gcode_cb(Tab* tab, const wxString& title, const t_config_option_key& opt_key, const boost::any& value) {
    tab->validate_custom_gcodes_was_shown = !Tab::validate_custom_gcode(title, boost::any_cast<std::string>(value));
    tab->update_dirty();
    tab->on_value_change(opt_key, value);
}

static void validate_custom_gcode_cb(Tab* tab, ConfigOptionsGroupShp opt_group, const t_config_option_key& opt_key, const boost::any& value) {
    tab->validate_custom_gcodes_was_shown = !Tab::validate_custom_gcode(opt_group->title, boost::any_cast<std::string>(value));
    tab->update_dirty();
    tab->on_value_change(opt_key, value);
}

void Tab::edit_custom_gcode(const t_config_option_key& opt_key)
{
    EditGCodeDialog dlg = EditGCodeDialog(this, opt_key, get_custom_gcode(opt_key));
    if (dlg.ShowModal() == wxID_OK) {
        set_custom_gcode(opt_key, dlg.get_edited_gcode());
        update_dirty();
        update();
    }
}

const std::string& Tab::get_custom_gcode(const t_config_option_key& opt_key)
{
    return m_config->opt_string(opt_key);
}

void Tab::set_custom_gcode(const t_config_option_key& opt_key, const std::string& value)
{
    DynamicPrintConfig new_conf = *m_config;
    new_conf.set_key_value(opt_key, new ConfigOptionString(value));
    load_config(new_conf);
}

const std::string& TabFilament::get_custom_gcode(const t_config_option_key& opt_key)
{
    return m_config->opt_string(opt_key, unsigned(0));
}

void TabFilament::set_custom_gcode(const t_config_option_key& opt_key, const std::string& value)
{
    std::vector<std::string> gcodes = static_cast<const ConfigOptionStrings*>(m_config->option(opt_key))->values;
    gcodes[0] = value;

    DynamicPrintConfig new_conf = *m_config;
    new_conf.set_key_value(opt_key, new ConfigOptionStrings(gcodes));
    load_config(new_conf);
}

void TabFilament::updateVentorList(const std::unordered_set<wxString>& ventorList, const wxString& curPreset)
{
    m_wcb_choiceVendor->Clear();
    m_wcb_choiceVendor->Append(_L("ALL"));
    for (auto& ventor : ventorList)
    {
        m_wcb_choiceVendor->Append(ventor);
    }

    //m_wcb_choiceVendor->SetSelection(curPreset);
    m_wcb_choiceVendor->SetStringSelection(curPreset);
}

void TabFilament::updatePrintList(const std::unordered_set<wxString>& printerList, const wxString& curPreset)
{
    m_wcb_choicePrintType->Clear();
    m_wcb_choicePrintType->Append(_L("ALL"));
    for (auto& ventor : printerList)
    {
        m_wcb_choicePrintType->Append(ventor);
    }

    //m_wcb_choicePrintType->SetSelection(curPreset);
    m_wcb_choicePrintType->SetStringSelection(curPreset);
}
void TabFilament::add_filament_overrides_page()
{
    //BBS
    PageShp page = add_options_page(L("Setting Overrides"), "custom-gcode_setting_override"); // ORCA: icon only visible on placeholders
    ConfigOptionsGroupShp optgroup = page->new_optgroup(L("Retraction"), L"param_retraction");

    auto append_override_line = [](ConfigOptionsGroupShp group, const std::string& key) {
        Option option = group->get_option(key);
        // Only the filament override page adds per-row inheritance controls.
        option.opt.gui_flags = "filament_override";
        group->append_single_option_line(option);
    };

    for (const std::string opt_key : {  "filament_retraction_length",
                                        "filament_z_hop",
                                        "filament_z_hop_types", 
                                        "filament_retract_lift_above",
                                        "filament_retract_lift_below",
                                        "filament_retract_lift_enforce",
                                        "filament_retraction_speed",
                                        "filament_deretraction_speed",
                                        "filament_retract_restart_extra",
                                        "filament_retraction_minimum_travel",
                                        "filament_retract_when_changing_layer",
                                        "filament_wipe",
                                        //BBS
                                        "filament_wipe_distance",
                                        "filament_retract_before_wipe",
                                        "filament_long_retractions_when_cut",
                                        "filament_retraction_distances_when_cut"
                                     })
        append_override_line(optgroup, opt_key);

    optgroup = page->new_optgroup(L("Retraction when switching material"), L"param_retraction_material_change");
    for (const std::string opt_key : {  "filament_retract_length_toolchange",
                                        "filament_retract_restart_extra_toolchange"
                                     })
        append_override_line(optgroup, opt_key);
}

void TabFilament::update_filament_overrides_page(const DynamicPrintConfig* printers_config)
{
    if (!m_active_page || m_active_page->title() != "Setting Overrides")
        return;

    auto is_nil = [this](const std::string& key, int index) {
        const auto* option = dynamic_cast<const ConfigOptionVectorBase*>(m_config->option(key));
        return option == nullptr || option->empty() ||
               option->is_nil(size_t(index) < option->size() ? size_t(index) : 0);
    };
    const bool machine_long_retraction = printers_config->opt_int("enable_long_retraction_when_cut") ==
                                         LongRectrationLevel::EnableFilament;
    for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups) {
        for (const auto& entry : group->opt_map()) {
            const std::string& key = entry.second.first;
            auto* multi = dynamic_cast<MultiVariantField*>(group->get_field(entry.first));
            if (multi == nullptr)
                continue;
            const bool long_retraction = key == "filament_long_retractions_when_cut" ||
                                         key == "filament_retraction_distances_when_cut";
            if (long_retraction)
                toggle_line(key, machine_long_retraction);
            for (const auto& control : multi->controls()) {
                const int index = control.opt_index;
                const bool have_retraction = is_nil("filament_retraction_length", index) ||
                                              m_config->opt_float("filament_retraction_length", index) > 0;
                bool allowed = key == "filament_retraction_length" || have_retraction;
                if (long_retraction)
                    allowed &= machine_long_retraction;
                if (key == "filament_retraction_distances_when_cut")
                    allowed &= !is_nil("filament_long_retractions_when_cut", index) &&
                               m_config->opt_bool("filament_long_retractions_when_cut", index);
                multi->set_override_state(index, !is_nil(key, index), allowed);
            }
        }
    }
}

void TabFilament::set_active_extruder_by_preset_index(int extruder_index)
{
    const size_t extruder_count = static_cast<const ConfigOptionFloats*>(
                                      m_preset_bundle->printers.get_edited_preset().config.option("nozzle_diameter"))
                                      ->values.size();

    if (extruder_index < 0 || extruder_index >= static_cast<int>(extruder_count)) {
        wxLogWarning("Invalid extruder index %d, ignoring.", extruder_index);
        return;
    }

    if (m_active_extruder == extruder_index)
        return;

    m_active_extruder = extruder_index;
}

void TabFilament::build()
{
    m_presets = &m_preset_bundle->filaments;
    load_initial_data();

    auto page = add_options_page(L("Filament"), "custom-gcode_filament"); // ORCA: icon only visible on placeholders
        //BBS
        auto optgroup = page->new_optgroup(L("Basic information"), L"param_information");
        // Set size as all another fields for a better alignment
        Option option = optgroup->get_option("filament_type");
        option.opt.width = Field::def_width();
        optgroup->append_single_option_line(option);
        optgroup->append_single_option_line("filament_vendor");
        optgroup->append_single_option_line("filament_soluble");
        // BBS
        optgroup->append_single_option_line("filament_is_support");
        //optgroup->append_single_option_line("filament_colour");
        optgroup->append_single_option_line("required_nozzle_HRC");
        optgroup->append_single_option_line("default_filament_colour");
        optgroup->append_single_option_line("filament_diameter");
        optgroup->append_single_option_line("filament_adhesiveness_category");
        optgroup->append_single_option_line("filament_flow_ratio");

        optgroup->append_single_option_line("enable_pressure_advance");
        optgroup->append_single_option_line("pressure_advance");

        optgroup->append_single_option_line("filament_density");
        optgroup->append_single_option_line("filament_shrink");
        optgroup->append_single_option_line("filament_shrinkage_compensation_z");
        optgroup->append_single_option_line("filament_cost");
        //BBS
        optgroup->append_single_option_line("temperature_vitrification");
		//add test
        optgroup->append_single_option_line("idle_temperature");
        Line line = { L("Recommended nozzle temperature"), L("Recommended nozzle temperature range of this filament. 0 means no set") };
        line.append_option(optgroup->get_option("nozzle_temperature_range_low"));
        line.append_option(optgroup->get_option("nozzle_temperature_range_high"));
        optgroup->append_line(line);
        optgroup->append_single_option_line("filament_pre_flush_volume");
        optgroup->append_single_option_line("filament_pre_flush_speed_ratio");
        optgroup->append_single_option_line("filament_pre_flush_tower_time");
        optgroup->append_single_option_line("filament_pre_flush_tower_volume");

        optgroup->m_on_change = [this, optgroup](t_config_option_key opt_key, boost::any value) {
            DynamicPrintConfig &filament_config = wxGetApp().preset_bundle->filaments.get_edited_preset().config;

            update_dirty();
            if (!m_postpone_update_ui && (opt_key == "nozzle_temperature_range_low" || opt_key == "nozzle_temperature_range_high")) {
                m_config_manipulation.check_nozzle_recommended_temperature_range(&filament_config);
            }
            on_value_change(opt_key, value);
        };


        optgroup = page->new_optgroup(L("Print chamber temperature"), L"param_chamber_temp");
        optgroup->append_single_option_line("chamber_temperature", "chamber-temperature");
        optgroup->append_single_option_line("activate_chamber_temp_control", "chamber-temperature");
        optgroup->append_single_option_line("activate_chamber_layer", "chamber-temperature");
        

        optgroup->append_separator();


        optgroup = page->new_optgroup(L("Print temperature"), L"param_extruder_temp");
        optgroup->append_single_option_line("nozzle_temperature_initial_layer");
        optgroup->append_single_option_line("nozzle_temperature");
        optgroup->append_single_option_line("material_flow_dependent_temperature");
        optgroup->append_single_option_line("material_flow_temp_graph");

        optgroup = page->new_optgroup(L("Bed temperature"), L"param_bed_temp");
        line = { L("Cool Plate"), L("Bed temperature when cool plate is installed. Value 0 means the filament does not support to print on the Cool Plate") };
        line.append_option(optgroup->get_option("cool_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("cool_plate_temp"));
        optgroup->append_line(line);

        line = { L("Engineering plate"), L("Bed temperature when engineering plate is installed. Value 0 means the filament does not support to print on the Engineering Plate") };
        line.append_option(optgroup->get_option("eng_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("eng_plate_temp"));
        optgroup->append_line(line);

        line = {L("Smooth PEI Plate / High Temp Plate"), L("Bed temperature when Smooth PEI Plate/High temperature plate is installed. Value 0 means the filament does not support to print on the Smooth PEI Plate/High Temp Plate") };
        line.append_option(optgroup->get_option("hot_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("hot_plate_temp"));
        optgroup->append_line(line);

        line = {L("Textured PEI Plate"), L("Bed temperature when Textured PEI Plate is installed. Value 0 means the filament does not support to print on the Textured PEI Plate")};
        line.append_option(optgroup->get_option("textured_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("textured_plate_temp"));
        optgroup->append_line(line);

        line = {L("Customized Plate"), L("Bed temperature when cool plate is installed. Value 0 means the filament does not support to print on the Customized Plate")};
        line.append_option(optgroup->get_option("customized_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("customized_plate_temp"));
        optgroup->append_line(line);

        line = {L("Epoxy Resin Plate"), L("Bed temperature for layers except the initial one. Value 0 means the filament does not support to print on the Epoxy Resin Plate")};
        line.append_option(optgroup->get_option("epoxy_resin_plate_temp_initial_layer"));
        line.append_option(optgroup->get_option("epoxy_resin_plate_temp"));
        optgroup->append_line(line);

        optgroup->m_on_change = [this](t_config_option_key opt_key, boost::any value)
        {
            DynamicPrintConfig& filament_config = wxGetApp().preset_bundle->filaments.get_edited_preset().config;

            update_dirty();
            /*if (opt_key == "cool_plate_temp" || opt_key == "cool_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btPC, &filament_config);
            }
            else if (opt_key == "eng_plate_temp" || opt_key == "eng_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btEP, &filament_config);
            }
            else if (opt_key == "hot_plate_temp" || opt_key == "hot_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btPEI, &filament_config);
            }
            else if (opt_key == "textured_plate_temp" || opt_key == "textured_plate_temp_initial_layer") {
                m_config_manipulation.check_bed_temperature_difference(BedType::btPTE, &filament_config);
            }
            else */if (opt_key == "chamber_temperatures") {
                m_config_manipulation.check_chamber_temperature(&filament_config);
            }

            on_value_change(opt_key, value);
        };

        //BBS
        optgroup = page->new_optgroup(L("Volumetric speed limitation"), L"param_volumetric_speed");
        optgroup->append_single_option_line("filament_max_volumetric_speed");

        //line = { "", "" };
        //line.full_width = 1;
        //line.widget = [this](wxWindow* parent) {
        //    return description_line_widget(parent, &m_volumetric_speed_description_line);
        //};
        //optgroup->append_line(line);

    page = add_options_page(L("Cooling"), "custom-gcode_cooling_fan"); // ORCA: icon only visible on placeholders

        //line = { "", "" };
        //line.full_width = 1;
        //line.widget = [this](wxWindow* parent) {
        //    return description_line_widget(parent, &m_cooling_description_line);
        //};
        //optgroup->append_line(line);
        optgroup = page->new_optgroup(L("Cooling for specific layer"), L"param_cooling_specific_layer");
        optgroup->append_single_option_line("close_fan_the_first_x_layers", "auto-cooling");
        optgroup->append_single_option_line("full_fan_speed_layer");

        optgroup        = page->new_optgroup(L("Model fan"), L"param_cooling_part_fan");
        line = { L("Min fan speed threshold"), L("Part cooling fan speed will start to run at min speed when the estimated layer time is no longer than the layer time in setting. When layer time is shorter than threshold, fan speed is interpolated between the minimum and maximum fan speed according to layer printing time") };
        line.label_path = "auto-cooling";
        line.append_option(optgroup->get_option("fan_min_speed"));
        line.append_option(optgroup->get_option("fan_cooling_layer_time"));
        optgroup->append_line(line);
        line = { L("Max fan speed threshold"), L("Part cooling fan speed will be max when the estimated layer time is shorter than the setting value") };
        line.label_path = "auto-cooling";
        line.append_option(optgroup->get_option("fan_max_speed"));
        line.append_option(optgroup->get_option("slow_down_layer_time"));
        optgroup->append_line(line);
        optgroup->append_single_option_line("reduce_fan_stop_start_freq");
        optgroup->append_single_option_line("slow_down_for_layer_cooling", "auto-cooling");
        optgroup->append_single_option_line("cooling_slowdown_logic");
        optgroup->append_single_option_line("cooling_perimeter_transition_distance");
        optgroup->append_single_option_line("slow_down_min_speed");

        optgroup->append_single_option_line("enable_overhang_bridge_fan", "auto-cooling");
        optgroup->append_single_option_line("overhang_fan_threshold", "auto-cooling");
        optgroup->append_single_option_line("overhang_fan_speed", "auto-cooling");
        optgroup->append_single_option_line("support_material_interface_fan_speed");

        optgroup = page->new_optgroup(L("Side Fan"), L"param_cooling_aux_fan");
        optgroup->append_single_option_line("additional_cooling_fan_speed", "auxiliary-fan");
        optgroup->append_single_option_line("enable_special_area_additional_cooling_fan", "auxiliary-fan");
        optgroup->append_single_option_line("cool_special_cds_fan_speed", "enable_special_area_additional_cooling_fan");
        optgroup->append_single_option_line("cool_cds_fan_start_at_height");

        optgroup = page->new_optgroup(L("Back Fan"),L"param_cooling_exhaust");

        optgroup->append_single_option_line("activate_air_filtration", "air-filtration");

        line = {L("During print"), ""};
        line.append_option(optgroup->get_option("during_print_exhaust_fan_speed"));
        optgroup->append_line(line);


        line = {L("Complete print"), ""};
        line.append_option(optgroup->get_option("complete_print_exhaust_fan_speed"));
        optgroup->append_line(line);
        //BBS
        add_filament_overrides_page();
        const int gcode_field_height = 150; // 150
        const int notes_field_height = 250; // 250

        auto edit_custom_gcode_fn = [this](const t_config_option_key& opt_key) { edit_custom_gcode(opt_key); };

    page = add_options_page(L("Advanced"), "custom-gcode_advanced"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Filament start G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("filament_start_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;// 150;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Filament end G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("filament_end_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;// 150;
        optgroup->append_single_option_line(option);

    page = add_options_page(L("Multimaterial"), "custom-gcode_multi_material"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Wipe tower parameters"), "param_tower");
        optgroup->append_single_option_line("filament_minimal_purge_on_wipe_tower");
        for (const char *key : wipe_tower_bridge_span_keys)
            optgroup->append_single_option_line(key);

        optgroup = page->new_optgroup(L("Toolchange parameters with single extruder MM printers"), "param_toolchange");
        optgroup->append_single_option_line("filament_loading_speed_start", "semm");
        optgroup->append_single_option_line("filament_loading_speed", "semm");
        optgroup->append_single_option_line("filament_unloading_speed_start", "semm");
        optgroup->append_single_option_line("filament_unloading_speed", "semm");
        optgroup->append_single_option_line("filament_toolchange_delay", "semm");
        optgroup->append_single_option_line("filament_cooling_moves", "semm");
        optgroup->append_single_option_line("filament_cooling_initial_speed", "semm");
        optgroup->append_single_option_line("filament_cooling_final_speed", "semm");
        optgroup->append_single_option_line("filament_stamping_loading_speed");
        optgroup->append_single_option_line("filament_stamping_distance");

        create_line_with_widget(optgroup.get(), "filament_ramming_parameters", "", [this](wxWindow* parent) {
            auto ramming_dialog_btn = new wxButton(parent, wxID_ANY, _(L("Ramming settings"))+dots, wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
            wxGetApp().UpdateDarkUI(ramming_dialog_btn);
            ramming_dialog_btn->SetFont(Slic3r::GUI::wxGetApp().normal_font());
            ramming_dialog_btn->SetSize(ramming_dialog_btn->GetBestSize());
            auto sizer = new wxBoxSizer(wxHORIZONTAL);
            sizer->Add(ramming_dialog_btn);

            ramming_dialog_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent& e) {
                RammingDialog dlg(this,(m_config->option<ConfigOptionStrings>("filament_ramming_parameters"))->get_at(0));
                if (dlg.ShowModal() == wxID_OK) {
                    load_key_value("filament_ramming_parameters", dlg.get_parameters());
                    update_changed_ui();
                }
            });
            return sizer;
        });


        optgroup = page->new_optgroup(L("Toolchange parameters with multi extruder MM printers"));
        optgroup->append_single_option_line("filament_multitool_ramming");
        optgroup->append_single_option_line("filament_multitool_ramming_volume");
        optgroup->append_single_option_line("filament_multitool_ramming_flow");


        page     = add_options_page(L("Notes"), "custom-gcode_note"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Notes"),"note", 0);
        optgroup->label_width = 0;
        option = optgroup->get_option("filament_notes");
        option.opt.full_width = true;
        option.opt.height = notes_field_height;// 250;
        optgroup->append_single_option_line(option);
#if 0
    //page = add_options_page(L("Dependencies"), "advanced");
    //    optgroup = page->new_optgroup(L("Profile dependencies"));
    //    create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
    //        return compatible_widget_create(parent, m_compatible_printers);
    //    });

    //    option = optgroup->get_option("compatible_printers_condition");
    //    option.opt.full_width = true;
    //    optgroup->append_single_option_line(option);

    //    create_line_with_widget(optgroup.get(), "compatible_prints", "", [this](wxWindow* parent) {
    //        return compatible_widget_create(parent, m_compatible_prints);
    //    });

    //    option = optgroup->get_option("compatible_prints_condition");
    //    option.opt.full_width = true;
    //    optgroup->append_single_option_line(option);

    //    build_preset_description_line(optgroup.get());
#endif
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabFilament::reload_config()
{
    update_filament_nozzle_variant_switch_impl(false);
    this->compatible_widget_reload(m_compatible_printers);
    this->compatible_widget_reload(m_compatible_prints);
    Tab::reload_config();
}

//void TabFilament::update_volumetric_flow_preset_hints()
//{
//    wxString text;
//    try {
//        text = from_u8(PresetHints::maximum_volumetric_flow_description(*m_preset_bundle));
//    } catch (std::exception &ex) {
//        text = _(L("Volumetric flow hints not available")) + "\n\n" + from_u8(ex.what());
//    }
//    m_volumetric_speed_description_line->SetText(text);
//}

void TabFilament::update_description_lines()
{
    Tab::update_description_lines();

    if (!m_active_page)
        return;

    if (m_active_page->title() == "Cooling" && m_cooling_description_line)
        m_cooling_description_line->SetText(from_u8(PresetHints::cooling_description(m_presets->get_edited_preset())));
    //BBS
    //if (m_active_page->title() == "Filament" && m_volumetric_speed_description_line)
    //    this->update_volumetric_flow_preset_hints();
}

void TabFilament::toggle_options()
{
    if (!m_active_page)
        return;
    bool is_BBL_printer = false;
    bool is_creality_vendor = false;
    if (m_preset_bundle) {
      is_BBL_printer =wxGetApp().preset_bundle->is_bbl_vendor();
      is_creality_vendor = wxGetApp().preset_bundle->is_cx_vendor();
    }
    const bool is_belt_machine = wxGetApp().preset_bundle->machine_is_belt();

    auto cfg = m_preset_bundle->printers.get_edited_preset().config;
    if (m_active_page->title() == L("Cooling")) {
      bool has_enable_overhang_bridge_fan = m_config->opt_bool("enable_overhang_bridge_fan", 0);
      for (auto el : {"overhang_fan_speed", "overhang_fan_threshold"})
            toggle_option(el, has_enable_overhang_bridge_fan);

      toggle_option("additional_cooling_fan_speed", cfg.opt_bool("auxiliary_fan"));
      toggle_option("enable_special_area_additional_cooling_fan", cfg.opt_bool("auxiliary_fan"));
      bool enable_special_fan = m_config->opt_bool("enable_special_area_additional_cooling_fan", 0);
      toggle_option("cool_special_cds_fan_speed", enable_special_fan);
     
      bool has_slow_down_for_layer_cooling = m_config->opt_bool("slow_down_for_layer_cooling", 0);
      toggle_option("slow_down_min_speed", has_slow_down_for_layer_cooling);
      toggle_option("cooling_slowdown_logic", has_slow_down_for_layer_cooling);

      // Prusa Cooling Slowdown logic
      const auto cooling_logic = CoolingSlowdownLogicType(m_config->opt_enum("cooling_slowdown_logic", 0));
      const bool enable_transition_distance = (cooling_logic == CoolingSlowdownLogicType::ConsistentSurface);
      toggle_option("cooling_perimeter_transition_distance", enable_transition_distance && has_slow_down_for_layer_cooling);

      // Orca: toggle dont slow down for external perimeters if
    }
    if (m_active_page->title() == L("Filament"))
    {
        if (auto* multi = dynamic_cast<MultiVariantField*>(m_active_page->get_field("pressure_advance"))) {
            // Child indices are preset source rows, not visible positions or physical nozzle IDs.
            for (const auto& control : multi->controls())
                control.field->toggle(m_config->opt_bool("enable_pressure_advance", control.opt_index));
        } else {
            toggle_option("pressure_advance", m_config->opt_bool("enable_pressure_advance", 0));
        }
        auto support_multi_bed_types = is_BBL_printer || cfg.opt_bool("support_multi_bed_types");
        toggle_line("cool_plate_temp_initial_layer", support_multi_bed_types );
        toggle_line("eng_plate_temp_initial_layer", support_multi_bed_types);
        toggle_line("textured_plate_temp_initial_layer", support_multi_bed_types);
        toggle_line("epoxy_resin_plate_temp_initial_layer", support_multi_bed_types);
        toggle_line("customized_plate_temp_initial_layer", support_multi_bed_types);

        if (is_creality_vendor){
            toggle_line("eng_plate_temp_initial_layer", false);
        } 
        else {
            toggle_line("epoxy_resin_plate_temp_initial_layer", false);
        }

        toggle_line("filament_shrink", !is_belt_machine);
        toggle_line("filament_shrinkage_compensation_z", !is_belt_machine);

        const bool in_tower_filament_change = cfg.has("prime_tower_toolchange_at_start") &&
                                              cfg.opt_bool("prime_tower_toolchange_at_start");
        toggle_line("filament_pre_flush_tower_time", in_tower_filament_change);
        toggle_line("filament_pre_flush_tower_volume", in_tower_filament_change);
        
        bool _bmaterial_flow_dependent_temperature = m_config->opt_bool("material_flow_dependent_temperature",0);
        toggle_option("material_flow_temp_graph", _bmaterial_flow_dependent_temperature);
    }
    if (m_active_page->title() == L("Setting Overrides"))
        update_filament_overrides_page(&cfg);

    if (m_active_page->title() == L("Multimaterial")) {
        const bool show_tower_bridge_spans = has_nozzle_type_parameters(*m_config) &&
            is_multi_diameter_execution_candidate(cfg, m_preset_bundle->project_config);
        for (const char *key : wipe_tower_bridge_span_keys)
            toggle_line(key, show_tower_bridge_spans);

        // Orca: hide specific settings for BBL printers
        for (auto el : {"filament_minimal_purge_on_wipe_tower", "filament_loading_speed_start", "filament_loading_speed",
                        "filament_unloading_speed_start", "filament_unloading_speed", "filament_toolchange_delay", "filament_cooling_moves",
                        "filament_cooling_initial_speed", "filament_cooling_final_speed"})
            toggle_option(el, !is_BBL_printer);
    }

    toggleByUserMode();
}

void TabFilament::on_value_change(const std::string& opt_key, const boost::any& value)
{
    const auto [base_key, source_index] = split_process_variant_option_id(opt_key);
    if (!m_postpone_update_ui) {
        const int index = std::max(0, source_index);
        if (base_key == "nozzle_temperature")
            m_config_manipulation.check_nozzle_temperature_range(m_config, index);
        else if (base_key == "nozzle_temperature_initial_layer")
            m_config_manipulation.check_nozzle_temperature_initial_layer_range(m_config, index);
    }
    Tab::on_value_change(base_key, value);
}

void TabFilament::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptSLA)
        return; // ys_FIXME

    m_config_manipulation.check_filament_max_volumetric_speed(m_config);

    m_update_cnt++;

    update_description_lines();

    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    toggle_options();

    m_update_cnt--;

    if (m_update_cnt == 0)
        wxGetApp().mainframe->on_config_changed(m_config);
}

bool TabFilament::changedSelectFilament(std::string presetName)
{
    //m_preset_bundle->physical_printers.unselect_printer();
    //// select preset
    //std::string preset_name = presetName;
    //select_preset(Preset::remove_suffix_modified(preset_name));

    //const std::string& preset_name = wxGetApp().preset_bundle->filaments.get_preset_name_by_alias(presetName);
    //wxGetApp().get_tab(m_type)->select_preset(preset_name);

    const std::string clean_preset_name = Preset::remove_suffix_modified(presetName);
    std::string       preset_name       = clean_preset_name;
    if (m_preset_bundle->filaments.find_preset(preset_name, false) == nullptr)
        preset_name = wxGetApp().preset_bundle->filaments.get_preset_name_by_alias(clean_preset_name);
    if (m_preset_bundle->filaments.find_preset(preset_name, false) == nullptr)
        preset_name = wxGetApp().preset_bundle->get_preset_name_by_alias(Preset::TYPE_FILAMENT, clean_preset_name);

    if (m_type == Preset::TYPE_PRINTER && !m_presets_choice->is_selected_physical_printer())
        m_preset_bundle->physical_printers.unselect_printer();

    // select preset
    //std::string preset_name = m_presets_choice->GetString(selection).ToUTF8().data();
    bool optRes = select_preset(Preset::remove_suffix_modified(preset_name));
    return optRes;
}

void TabFilament::clear_pages()
{
    Tab::clear_pages();

    m_volumetric_speed_description_line = nullptr;
	m_cooling_description_line = nullptr;

    //BBS: GUI refactor
    m_overrides_options.clear();
}

void TabFilament::create_preset_tab()
{
    Bind(wxEVT_DESTROY, [this](wxWindowDestroyEvent& event) {
        filament_variant_states().erase(this);
        shared_nozzle_transfer_states().erase(this);
        event.Skip();
    });

#ifdef __WXGTK__
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetDoubleBuffered(true);
    Bind(wxEVT_ERASE_BACKGROUND, [](wxEraseEvent&) {});
#endif
    //move to ParamsPanel
/*#ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif //__WINDOWS__*/
    auto panel = this;

    m_preset_bundle = wxGetApp().preset_bundle;

    // Vertical sizer to hold the choice menu and the rest of the page.
/*#ifdef __WXOSX__
    auto  *main_sizer = new wxBoxSizer(wxVERTICAL);
    main_sizer->SetSizeHints(this);
    this->SetSizer(main_sizer);

    // Create additional panel to Fit() it from OnActivate()
    // It's needed for tooltip showing on OSX
    m_tmp_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
    auto panel = m_tmp_panel;
    auto  sizer = new wxBoxSizer(wxVERTICAL);
    m_tmp_panel->SetSizer(sizer);
    m_tmp_panel->Layout();

    main_sizer->Add(m_tmp_panel, 1, wxEXPAND | wxALL, 0);
#else
    Tab *panel = this;
    auto  *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->SetSizeHints(panel);
    panel->SetSizer(sizer);
#endif //__WXOSX__*/

// BBS: model config
    if (m_type < Preset::TYPE_COUNT) {
        // preset chooser
        m_presets_choice = new TabPresetComboBox(panel, m_type);
        m_presets_choice->SetSize(0, 0);
        m_presets_choice->Hide();
        // m_presets_choice->SetFont(Label::Body_10); // BBS
        m_presets_choice->set_selection_changed_function([this](int selection) {
            if (!m_presets_choice->selection_is_changed_according_to_physical_printers())
            {
                if (m_type == Preset::TYPE_PRINTER && !m_presets_choice->is_selected_physical_printer())
                    m_preset_bundle->physical_printers.unselect_printer();

                // select preset
                const std::string preset_name = m_presets_choice->preset_name_for_item(selection);
                if (preset_name.empty() || !m_presets_choice->presets()->find_preset(preset_name, false)) {
                    BOOST_LOG_TRIVIAL(warning) << "Filament selection: missing preset for item=" << selection;
                    return;
                }
                select_preset(preset_name);
            }
            });
    }

    //printType
    auto color = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);

    //buttons
    m_scaled_buttons.reserve(6);
    m_scaled_bitmaps.reserve(4);

    m_top_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    // BBS: open this tab by select first
    m_top_panel->SetBackgroundColour(settings_panel_background(m_top_panel, preset_top_panel_colour()));
    m_top_panel->Bind(wxEVT_LEFT_UP, [this](auto& e) {
        restore_last_select_item();
        });


    //add_scaled_button(panel, &m_btn_compare_preset, "compare");
    add_border_hover_icon(m_top_panel, &m_btn_save_preset, "save", wxSize(FromDIP(24), FromDIP(24)));
    add_border_hover_icon(m_top_panel, &m_btn_delete_preset, "cross", wxSize(FromDIP(24), FromDIP(24)));
    m_btn_save_preset->Hide();
    //if (m_type == Preset::Type::TYPE_PRINTER)
    //    add_scaled_button(panel, &m_btn_edit_ph_printer, "cog");

    m_show_incompatible_presets = false;
    add_scaled_bitmap(this, m_bmp_show_incompatible_presets, "flag_red");
    add_scaled_bitmap(this, m_bmp_hide_incompatible_presets, "flag_green");

    //add_scaled_button(panel, &m_btn_hide_incompatible_presets, m_bmp_hide_incompatible_presets.name());

    //m_btn_compare_preset->SetToolTip(_L("Compare presets"));
    // TRN "Save current Settings"
    m_btn_save_preset->SetToolTip(wxString::Format(_L("Save current %s"), m_title));
    m_btn_delete_preset->SetToolTip(_(L("Delete this preset")));
    m_btn_delete_preset->Hide();

    /*add_scaled_button(panel, &m_question_btn, "question");
    m_question_btn->SetToolTip(_(L("Hover the cursor over buttons to find more information \n"
                                   "or click this button.")));

    add_scaled_button(panel, &m_search_btn, "search");
    m_search_btn->SetToolTip(format_wxstr(_L("Search in settings [%1%]"), "Ctrl+F"));*/

    // Bitmaps to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_lock, "unlock_normal");
    add_scaled_bitmap(this, m_bmp_value_unlock, "lock_normal");
    m_bmp_non_system = &m_bmp_white_bullet;
    // Bitmaps to be shown on the "Undo user changes" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_revert, "undo");
    add_scaled_bitmap(this, m_bmp_white_bullet, "dot");
    // Bitmap to be shown on the "edit" button before to each editable input field.
    add_scaled_bitmap(this, m_bmp_edit_value, "edit");

    set_tooltips_text();

    create_preset_undo_button();
    add_scaled_button(m_top_panel, &m_undo_to_sys_btn, m_bmp_white_bullet.name());
    add_border_hover_icon(m_top_panel, &m_btn_search, preset_search_icon_name(), wxSize(FromDIP(24), FromDIP(24)));
    m_btn_search->SetToolTip(_L("Search in preset"));

    //search input
    m_search_item = new StaticBox(m_top_panel);
    StateColor box_colour(std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    StateColor box_border_colour(std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Normal));

    m_search_item->SetBackgroundColor(box_colour);
    m_search_item->SetBorderColor(box_border_colour);
    m_search_item->SetCornerRadius(5);


    //StateColor::darkModeColorFor(wxColour(238, 238, 238)), wxDefaultPosition, wxSize(m_top_panel->GetSize().GetWidth(), 3 * wxGetApp().em_unit()), 8);
    auto search_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_search_input = new TextInput(m_search_item, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(200), FromDIP(30)), 0 | wxBORDER_NONE);
    m_search_input->SetBackgroundColour(wxColour(238, 238, 238));
    m_search_input->SetForegroundColour(wxColour(43, 52, 54));
    m_search_input->SetFont(wxGetApp().bold_font());

    search_sizer->Add(new wxWindow(m_search_item, wxID_ANY, wxDefaultPosition, wxSize(0, 0)), 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(6));
    search_sizer->Add(m_search_input, 1, wxEXPAND | wxALL, FromDIP(2));
    //bbl for linux
    //search_sizer->Add(new wxWindow(m_search_input, wxID_ANY, wxDefaultPosition, wxSize(0, 0)), 0, wxEXPAND | wxLEFT, 16);


    m_search_item->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
        m_search_input->SetFocus();
        });

    m_search_input->Bind(wxCUSTOMEVT_EXIT_SEARCH, [this](wxCommandEvent&) {
        Freeze();

        m_btn_search->Show();
        m_search_item->Hide();

        m_search_item->Refresh();
        m_search_item->Update();
        m_search_item->Layout();

        this->GetParent()->Refresh();
        this->GetParent()->Update();
        this->GetParent()->Layout();
        Thaw();
        });

    m_search_item->SetSizer(search_sizer);
    m_search_item->Layout();
    search_sizer->Fit(m_search_item);

    m_search_item->Hide();
    //m_btn_search->SetId(wxID_FIND_PROCESS);

    m_btn_search->Bind(
        wxEVT_LEFT_DOWN,
        [this](auto& e) {
            Freeze();
            if (m_presets_choice)
                m_presets_choice->Hide();

            m_btn_save_preset->Hide();
            m_btn_delete_preset->Hide(); // ORCA: fixes delete preset button visible while search box focused
            m_undo_btn->Hide();          // ORCA: fixes revert preset button visible while search box focused
            m_btn_search->Hide();
            m_search_item->Show();

            this->GetParent()->Refresh();
            this->GetParent()->Update();
            this->GetParent()->Layout();

            wxGetApp().plater()->search(false, m_type, m_top_panel->GetParent(), m_search_input, m_btn_search);
            Thaw();

        });

    m_undo_to_sys_btn->Bind(wxEVT_LEFT_DOWN, ([this](auto& e) { on_roll_back_value(true); }));
    /* m_search_btn->Bind(wxEVT_BUTTON, [](wxCommandEvent) { wxGetApp().plater()->search(false); });*/

    // Colors for ui "decoration"
    m_sys_label_clr = wxGetApp().get_label_clr_sys();
    m_modified_label_clr = wxGetApp().get_label_clr_modified();
    m_default_text_clr = wxGetApp().get_label_clr_default();

    m_main_sizer = new wxBoxSizer(wxVERTICAL);
    m_top_sizer = new wxBoxSizer(wxHORIZONTAL);


    // BBS: model config
    if (m_presets_choice) {
        m_presets_choice->Reparent(m_top_panel);
        //m_top_sizer->Add(m_presets_choice, 1, wxLEFT | wxRIGHT | wxALIGN_CENTER_VERTICAL, 1);
    }
    else {
        m_top_sizer->AddSpacer(10);
        m_top_sizer->AddStretchSpacer(1);
    }
    // new Layout

    create_preset_filters(_L("Type"));

    //m_top_sizer->Add(m_undo_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 5);
    // Not laid out in this tab either: hidden for the same reason.
    m_undo_btn->Hide();
    const float scale_factor = /*wxGetApp().*/em_unit(this) * 0.1;// GetContentScaleFactor();
#ifndef DISABLE_UNDO_SYS
    m_top_sizer->Add(m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_top_sizer->AddSpacer(8);
#else
    // Not laid out: hidden, or it stays at the panel's top-left corner, behind the preset combo.
    m_undo_to_sys_btn->Hide();
#endif
    //m_top_sizer->Add(m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    //m_top_sizer->Add(m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    m_btn_save_preset->Hide();
    m_btn_delete_preset->Hide();
    m_top_sizer->Add(m_btn_search, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    m_top_sizer->Add(m_search_item, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    //m_search_item->Show();
    m_top_sizer->AddStretchSpacer(8);

    // new Layout
    if (dynamic_cast<TabPrint*>(this) == nullptr) {
        m_static_title = new Label(m_top_panel, Label::Body_12, _L("Advance"));
        m_static_title->Wrap(-1);
        // BBS: open this tab by select first
        m_static_title->Bind(wxEVT_LEFT_UP, [this](auto& e) {
            restore_last_select_item();
            });
        m_top_sizer->Add(m_static_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
        m_mode_view = new SwitchButton(m_top_panel);
        //m_top_sizer->AddSpacer(4);
        m_top_sizer->Add(m_mode_view, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    }

    //m_top_sizer->AddSpacer(10);

    m_top_sizer->SetMinSize(-1, 3 * m_em_unit);
    m_top_panel->SetSizer(m_top_sizer);
    //m_top_panel->SetBackgroundColour(wxColor(255, 0, 0));
    if (m_presets_choice)
        m_main_sizer->Add(m_top_panel, 0, wxEXPAND | wxUP | wxDOWN, m_em_unit);
    else
        m_top_panel->Hide();

    //m_top_panel->Hide();

#if 0
#ifdef _MSW_DARK_MODE
    // Sizer with buttons for mode changing
    if (wxGetApp().tabs_as_menu())
#endif
        m_mode_sizer = new ModeSizer(panel, int(0.5 * em_unit(this)));

    const float scale_factor = /*wxGetApp().*/em_unit(this) * 0.1;// GetContentScaleFactor();
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 0, wxEXPAND | wxBOTTOM, 3);
    m_hsizer->Add(m_presets_choice, 0, wxLEFT | wxRIGHT | wxTOP | wxALIGN_CENTER_VERTICAL, 3);
    m_hsizer->AddSpacer(int(4 * scale_factor));
    m_hsizer->Add(m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(4 * scale_factor));
    m_hsizer->Add(m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL);
    if (m_btn_edit_ph_printer) {
        m_hsizer->AddSpacer(int(4 * scale_factor));
        m_hsizer->Add(m_btn_edit_ph_printer, 0, wxALIGN_CENTER_VERTICAL);
    }
    m_hsizer->AddSpacer(int(/*16*/8 * scale_factor));
    m_hsizer->Add(m_btn_hide_incompatible_presets, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8 * scale_factor));
    m_hsizer->Add(m_question_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->Add(m_undo_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_search_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8 * scale_factor));
    m_hsizer->Add(m_btn_compare_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(16 * scale_factor));
    // m_hsizer->AddStretchSpacer(32);
    // StretchSpacer has a strange behavior under OSX, so
    // There is used just additional sizer for m_mode_sizer with right alignment
    if (m_mode_sizer) {
        auto mode_sizer = new wxBoxSizer(wxVERTICAL);
        // Don't set the 2nd parameter to 1, making the sizer rubbery scalable in Y axis may lead
        // to wrong vertical size assigned to wxBitmapComboBoxes, see GH issue #7176.
        mode_sizer->Add(m_mode_sizer, 0, wxALIGN_RIGHT);
        m_hsizer->Add(mode_sizer, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, wxOSX ? 15 : 10);
    }

    //Horizontal sizer to hold the tree and the selected page.
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 1, wxEXPAND, 0);

    //left vertical sizer
    m_left_sizer = new wxBoxSizer(wxVERTICAL);
    m_hsizer->Add(m_left_sizer, 0, wxEXPAND | wxLEFT | wxTOP | wxBOTTOM, 3);
#endif
    // tree
    m_tabctrl = new TabCtrl(panel->GetParent(), wxID_ANY, wxDefaultPosition, wxSize(-1, -1),
        wxTR_NO_BUTTONS | wxTR_HIDE_ROOT | wxTR_SINGLE | wxTR_NO_LINES | wxBORDER_NONE | wxWANTS_CHARS | wxTR_FULL_ROW_HIGHLIGHT, true);
    m_tabctrl->Bind(wxEVT_RIGHT_DOWN, [this](auto& e) {}); // disable right select
    //m_tabctrl->SetBackgroundColor(wxColor(0, 255, 0));
    //m_left_sizer->Add(m_tabctrl, 1, wxEXPAND);
    const int img_sz = int(32 * scale_factor + 0.5f);
    m_icons = new wxImageList(img_sz, img_sz, false, 1);
    // Index of the last icon inserted into $self->{icons}.
    m_icon_count = -1;
    m_tabctrl->AssignImageList(m_icons);
    wxGetApp().UpdateDarkUI(m_tabctrl);

    // Delay processing of the following handler until the message queue is flushed.
    // This helps to process all the cursor key events on Windows in the tree control,
    // so that the cursor jumps to the last item.
    // BBS: bold selection
    m_tabctrl->Bind(wxEVT_TAB_SEL_CHANGING, [this](wxCommandEvent& event) {
        if (m_disable_tree_sel_changed_event)
            return;
        const auto sel_item = m_tabctrl->GetSelection();
        //OutputDebugStringA("wxEVT_TAB_SEL_CHANGING ");
        //OutputDebugStringA(m_title.c_str());
        //const auto selection = sel_item >= 0 ? m_tabctrl->GetItemText(sel_item) : "";
        //OutputDebugString(selection);
        //OutputDebugStringA("\n");
        m_tabctrl->SetItemBold(sel_item, false);
        });
    m_tabctrl->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& event) {
#ifdef __linux__
        // Events queue is opposite On Linux. wxEVT_SET_FOCUS invokes after wxEVT_TAB_SEL_CHANGED,
        // and a result wxEVT_KILL_FOCUS doesn't invoke for the TextCtrls.
        // So, call SetFocus explicitly for this control before changing of the selection.
        // Only when the focus is already in these settings: a page change that follows a selection in the
        // 3D scene must leave the keyboard there, or Delete and Ctrl+C/V go to this (often hidden) control.
        if (wxWindow* focus = wxWindow::FindFocus();
            focus != nullptr && (m_tabctrl->IsDescendant(focus) || (m_parent != nullptr && m_parent->IsDescendant(focus))))
            m_tabctrl->SetFocus();
#endif
        if (!m_disable_tree_sel_changed_event && !m_pages.empty()) {
            if (m_page_switch_running)
                m_page_switch_planned = true;
            else {
                m_page_switch_running = true;
                do {
                    m_page_switch_planned = false;
                    m_tabctrl->Update();
                } while (this->tree_sel_change_delayed(event));
                m_page_switch_running = false;
            }
        }
        });

    m_tabctrl->Bind(wxEVT_KEY_DOWN, &Tab::OnKeyDown, this);

    //m_main_sizer->Add(m_tabctrl, 1, wxEXPAND | wxALL, 0 );

    this->SetSizer(m_main_sizer);
    //this->Layout();
    m_page_view = m_parent->get_paged_view();

    // Initialize the page.
/*#ifdef __WXOSX__
    auto page_parent = m_tmp_panel;
#else
    auto page_parent = this;
#endif

    m_page_view = new wxScrolledWindow(page_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_page_sizer = new wxBoxSizer(wxVERTICAL);
    m_page_view->SetSizer(m_page_sizer);
    m_page_view->SetScrollbars(1, 20, 1, 2);
    m_hsizer->Add(m_page_view, 1, wxEXPAND | wxLEFT, 5);*/

    //m_btn_compare_preset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) { compare_preset(); }));
    m_btn_save_preset->Bind(wxEVT_LEFT_DOWN, ([this](auto& e) { save_preset(); }));
    m_btn_delete_preset->Bind(wxEVT_LEFT_DOWN, ([this](auto& e) { delete_preset(); }));
    /*m_btn_hide_incompatible_presets->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) {
        toggle_show_hide_incompatible();
    }));

    if (m_btn_edit_ph_printer)
        m_btn_edit_ph_printer->Bind(wxEVT_BUTTON, [this](wxCommandEvent e) {
            if (m_preset_bundle->physical_printers.has_selection())
                m_presets_choice->edit_physical_printer();
            else
                m_presets_choice->add_physical_printer();
        });*/

        // Initialize the DynamicPrintConfig by default keys/values.
    build();
    update_filament_nozzle_variant_switch_impl(false);

    // ys_FIXME: Following should not be needed, the function will be called later
    // (update_mode->update_visibility->rebuild_page_tree). This does not work, during the
    // second call of rebuild_page_tree m_tabctrl->GetFirstVisibleItem(); returns zero
    // for some unknown reason (and the page is not refreshed until user does a selection).
    rebuild_page_tree();

    m_completed = true;
}

static constexpr int preset_editor_search_min_width = 96;

void Tab::place_preset_editor_controls(wxPanel& title_bar, wxSizer& title_row, wxPanel& workspace_header)
{
    // The printer and filament switches share a parent, so their owner-draw IDs must be distinct.
    for (wxWindow* control : {static_cast<wxWindow*>(m_static_title), static_cast<wxWindow*>(m_mode_view)}) {
        m_top_sizer->Detach(control);
        control->Reparent(&title_bar);
    }
    m_static_title->SetFont(Label::Body_14);
    bind_settings_label_background(*m_static_title);
    const wxSize toggle_size = title_bar.FromDIP(wxSize(34, 18));
    m_mode_view->SetMinSize(toggle_size);
    m_mode_view->SetSize(toggle_size);
    title_row.Add(m_static_title, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, title_bar.FromDIP(8));
    title_row.Add(m_mode_view, 0, wxALIGN_CENTER_VERTICAL);
    BindParameterControlFeedback(*m_mode_view);
    m_mode_view->SetCustomPainter([toggle = m_mode_view](wxDC& dc) {
        if (!paint_settings_panel_background(dc, *toggle)) {
            dc.SetBackground(wxBrush(toggle->GetParent()->GetBackgroundColour()));
            dc.Clear();
        }
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc));
        if (!gc)
            return;
        // The shared paint buffer can be larger than this control.
        const wxSize size = toggle->GetClientSize();
        const double unit = std::min({toggle->FromDIP(100) / 100.0, size.x / 34.0, size.y / 18.0});
        if (unit <= 0.0)
            return;
        gc->Translate((size.x - 34 * unit) / 2, (size.y - 18 * unit) / 2);
        gc->Scale(unit, unit);
        gc->SetPen(*wxTRANSPARENT_PEN);
        const bool on = toggle->GetValue(), dark = wxGetApp().dark_mode();
        const auto mouse = wxGetMouseState();
        const bool hovered = toggle->IsEnabled() && toggle->GetScreenRect().Contains(mouse.GetPosition());
        const auto track = CheckboxStyle::track(dark, on, enabled_for_paint(*toggle), hovered, hovered && mouse.LeftIsDown());
        gc->SetBrush(wxBrush(wxColour(track.r, track.g, track.b)));
        gc->DrawRoundedRectangle(0, 0, 34, 18, 9);
        gc->SetBrush(wxBrush(wxColour(on ? "#E9FFF1" : dark ? "#B2BAC6" : "#FFFFFF")));
        gc->DrawEllipse(on ? 19 : 3, 3, 12, 12);
    });
    show_preset_editor_controls(false);

    m_top_sizer->Detach(m_search_item);
    m_search_item->Reparent(&workspace_header);
    auto* search_row = m_search_item->GetSizer();
    search_row->Clear(false);
    search_row->Add(m_search_input, 1, wxALIGN_CENTER_VERTICAL);
    m_search_item->SetBorderWidth(0);
    m_search_item->SetCornerRadius(0);
    m_search_item->SetBackgroundColor(StateColor{});
    bind_settings_panel_background(*m_search_item);
#ifdef __WXMSW__
    // Keep the native editor and its painted frame in the same composition.
    m_search_item->SetDoubleBuffered(true);
    m_search_input->SetBackgroundStyle(wxBG_STYLE_PAINT);
#endif
    m_search_input->SetName("preset_editor_search");
    m_search_input->SetIcon(preset_search_icon_name());
    m_search_input->GetTextCtrl()->SetHint(_L("Search") + "...");
    m_search_input->SetMinSize(FromDIP(wxSize(preset_editor_search_min_width, 30)));
    auto* search_button = new Button(&workspace_header, wxEmptyString);
    search_button->SetName(_L("Search parameters"));
    search_button->SetToolTip(_L("Search parameters"));
    search_button->SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_search_item->Hide();
    m_btn_search->Hide();

    const auto size_search_button = [this, search_button] {
        const int extent = search_button->FromDIP(32);
        search_button->SetMinSize(wxSize(extent, extent));
        m_search_item->SetMinSize(wxSize(-1, extent));
    };
    size_search_button();
    search_button->Bind(wxEVT_DPI_CHANGED, [size_search_button](wxDPIChangedEvent& event) {
        size_search_button();
        event.Skip();
    });
    search_button->Bind(wxEVT_PAINT, [search_button](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(search_button);
        if (!paint_settings_panel_background(dc, *search_button)) {
            dc.SetBackground(wxBrush(search_button->GetParent()->GetBackgroundColour()));
            dc.Clear();
        }
        const wxSize size = search_button->GetClientSize();
        const bool dark = wxGetApp().dark_mode();
        const wxMouseState mouse = wxGetMouseState();
        if (search_button->GetScreenRect().Contains(mouse.GetPosition()) || search_button->HasFocus()) {
            std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc));
            if (gc) {
                gc->SetPen(*wxTRANSPARENT_PEN);
                gc->SetBrush(wxBrush(toolbar_button_feedback_colour(dark, mouse.LeftIsDown() && search_button->HasCapture())));
                gc->DrawRoundedRectangle(0, 0, size.x, size.y, search_button->FromDIP(4));
            }
        }

        wxBitmap icon = create_scaled_bitmap(dark ? "preset_search_trigger_dark" : "preset_search_trigger_light",
            search_button, 16);
#ifdef __WXMSW__
        if (icon.IsOk())
            icon.SetScaleFactor(1.0);
#endif
        if (icon.IsOk()) {
            const wxSize icon_size = icon.GetLogicalSize();
            dc.DrawBitmap(icon, (size.x - icon_size.x) / 2, (size.y - icon_size.y) / 2, true);
        }
    });
    BindParameterControlFeedback(*search_button);
    search_button->Bind(wxEVT_SET_FOCUS, [search_button](wxFocusEvent& event) {
        search_button->Refresh(false);
        event.Skip();
    });
    search_button->Bind(wxEVT_KILL_FOCUS, [search_button](wxFocusEvent& event) {
        search_button->Refresh(false);
        event.Skip();
    });

    class PresetEditorHeaderRow final : public wxBoxSizer
    {
    public:
        PresetEditorHeaderRow(TabCtrl& tabs, wxWindow& search, wxWindow& button, const bool& search_open)
            : wxBoxSizer(wxHORIZONTAL), m_tabs(tabs), m_search(search), m_button(button), m_search_open(search_open)
        {
            Add(&m_tabs, 0, wxEXPAND);
            Add(&m_search, 0, wxALIGN_CENTER_VERTICAL);
            Add(&m_button, 0, wxALIGN_CENTER_VERTICAL);
        }

        void RepositionChildren(const wxSize&) override
        {
            const auto position = GetPosition();
            const auto size = GetSize();
            const int preferred = m_tabs.GetPreferredTabWidth();
            const int search_min = m_search_open ? m_search.FromDIP(preset_editor_search_min_width)
                                                : std::min(size.x, m_button.GetEffectiveMinSize().x);
            // The open input uses spare space while the closed trigger keeps its icon button width.
            const int gap = preferred > 0 ? std::clamp(size.x - search_min, 0, m_search.FromDIP(12)) : 0;
            const int tabs_width = std::clamp(size.x - search_min - gap, 0, preferred);
            const wxRect tabs_bounds(position, wxSize(tabs_width, size.y));
            if (m_tabs.GetRect() != tabs_bounds)
                GetItem(&m_tabs)->SetDimension(tabs_bounds.GetPosition(), tabs_bounds.GetSize());
            wxWindow& control = m_search_open ? m_search : m_button;
            const int search_height = std::min(size.y, control.GetEffectiveMinSize().y);
            const int search_width = m_search_open ? size.x - tabs_width - gap : search_min;
            GetItem(&control)->SetDimension(position + wxPoint(size.x - search_width, (size.y - search_height) / 2),
                wxSize(search_width, search_height));
        }

    private:
        TabCtrl& m_tabs;
        wxWindow& m_search;
        wxWindow& m_button;
        const bool& m_search_open;
    };

    m_tabctrl->Reparent(&workspace_header);
    auto* row = new PresetEditorHeaderRow(*m_tabctrl, *m_search_item, *search_button, m_preset_editor_search_open);
    auto* header_sizer = new wxBoxSizer(wxVERTICAL);
    header_sizer->Add(row, 0, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(13));
    m_main_sizer->Detach(m_top_panel);
    m_top_panel->Hide();
    workspace_header.SetSizer(header_sizer);

    const auto show_search_input = [this, search_button, row](bool open) {
        m_preset_editor_search_open = open;
        if (open) {
            search_button->Hide();
            const wxColour background = settings_panel_background(m_search_item, *wxWHITE);
            m_search_item->SetBackgroundColour(background);
            m_search_input->SetBackgroundColour(background);
            m_search_input->SetIcon(preset_search_icon_name());
        } else {
            m_search_item->Hide();
        }

        // Size the incoming control while hidden to avoid painting at its previous bounds.
        row->Layout();
        if (open) {
            m_search_item->Layout();
            m_search_item->Show();
        } else {
            search_button->Show();
        }
    };
    const auto open_search = [this, show_search_input] {
        if (m_preset_editor_search_open)
            return;
        show_search_input(true);
#ifdef __WXMSW__
        // Commit the input and its focus border before presenting the layered results window.
        m_search_input->GetTextCtrl()->SetFocus();
        ::RedrawWindow(m_search_item->GetHandle(), nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        ::RedrawWindow(m_search_item->GetParent()->GetHandle(), nullptr, nullptr, RDW_ALLCHILDREN | RDW_UPDATENOW);
        ::GdiFlush();
#endif
        wxGetApp().plater()->search(false, m_type, m_search_item, m_search_input, m_search_item);
    };
    search_button->Bind(wxEVT_BUTTON, [open_search](wxCommandEvent&) { open_search(); });
    const auto on_search_click = [this, open_search](wxMouseEvent& event) {
        open_search();
        if (m_search_item->IsShown())
            event.Skip();
    };
    m_search_item->Bind(wxEVT_LEFT_DOWN, on_search_click);
    m_search_input->Bind(wxEVT_LEFT_DOWN, on_search_click);
    m_search_input->GetTextCtrl()->Bind(wxEVT_LEFT_DOWN, on_search_click);
    m_search_input->GetTextCtrl()->Bind(wxEVT_TEXT, [open_search](wxCommandEvent& event) {
        open_search();
        event.Skip();
    });
    m_search_input->GetTextCtrl()->Bind(wxEVT_CHAR_HOOK, [this, open_search](wxKeyEvent& event) {
        if (!m_preset_editor_search_open && (event.GetKeyCode() == WXK_RETURN || event.GetKeyCode() == WXK_NUMPAD_ENTER))
            open_search();
        else
            event.Skip();
    });
    m_search_input->Bind(wxCUSTOMEVT_EXIT_SEARCH, [this, search_button, show_search_input](wxCommandEvent&) {
        if (!m_preset_editor_search_open)
            return;

        const wxRect expanded_bounds = m_search_item->GetRect();
        const bool restore_focus = m_search_input->GetTextCtrl()->HasFocus();
        show_search_input(false);
        if (restore_focus && search_button->IsShownOnScreen())
            search_button->SetFocus();

        auto* header = search_button->GetParent();
        header->RefreshRect(expanded_bounds.Union(search_button->GetRect()), false);
        if (header->IsShownOnScreen())
            header->Update();
    });
}

void Tab::create_preset_filters(const wxString& second_label)
{
    m_preset_filters = new wxPanel(m_top_panel, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                                   wxTAB_TRAVERSAL | wxCLIP_CHILDREN);
    auto* fields = new wxBoxSizer(wxHORIZONTAL);
    m_preset_filters->SetSizer(fields);
    auto* vendor = new wxStaticText(m_preset_filters, wxID_ANY, _L("Vendor"));
    auto* type = new wxStaticText(m_preset_filters, wxID_ANY, second_label);
    m_wcb_choiceVendor = new TabPresetComboBox(m_preset_filters, Preset::TYPE_INVALID);
    m_wcb_choicePrintType = new TabPresetComboBox(m_preset_filters, Preset::TYPE_INVALID);
    m_wcb_choiceVendor->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) {
        m_parent->setCurVentor(m_wcb_choiceVendor->GetValue().ToStdString());
    });
    m_wcb_choicePrintType->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) {
        m_parent->setCurType(m_wcb_choicePrintType->GetValue().ToStdString());
    });
    fields->Add(vendor, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT);
    fields->Add(m_wcb_choiceVendor, 3, wxALIGN_CENTER_VERTICAL);
    fields->AddSpacer(0);
    fields->Add(type, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT);
    fields->Add(m_wcb_choicePrintType, 4, wxALIGN_CENTER_VERTICAL);
    bind_settings_panel_background(*m_preset_filters);
    bind_settings_label_background(*vendor);
    bind_settings_label_background(*type);
    m_top_sizer->Add(m_preset_filters, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(20));
}

void Tab::place_preset_filters(wxPanel& row)
{
    m_top_sizer->Detach(m_preset_filters);
    m_preset_filters->Reparent(&row);
    row.GetSizer()->Add(m_preset_filters, 1, wxALIGN_CENTER_VERTICAL | wxLEFT);
    refresh_preset_filter_theme();
}

void Tab::rescale_preset_filters()
{
    auto* fields = m_preset_filters->GetSizer();
    auto* vendor_label = fields->GetItem(size_t(0));
    auto* second_label = fields->GetItem(size_t(3));
    const int label_gap = FromDIP(12);
    const int group_gap = FromDIP(24);
    vendor_label->SetBorder(label_gap);
    second_label->SetBorder(label_gap);
    fields->GetItem(size_t(2))->SetMinSize(wxSize(group_gap, 0));

    auto* row = m_preset_filters->GetParent()->GetSizer();
    row->GetItem(m_preset_filters)->SetBorder(FromDIP(PresetScopeLayout::filter_gap));
    m_wcb_choiceVendor->SetMinSize(FromDIP(wxSize(76, 30)));
    m_wcb_choicePrintType->SetMinSize(FromDIP(wxSize(76, 30)));
    const int labels_width = vendor_label->GetWindow()->GetBestSize().x +
        second_label->GetWindow()->GetBestSize().x;
    m_preset_filters->SetMaxSize(wxSize(labels_width + 2 * label_gap + group_gap + FromDIP(420), -1));
    m_preset_filters->InvalidateBestSize();
}

void Tab::refresh_preset_filter_theme()
{
    if (!m_preset_filters)
        return;
    const bool dark = wxGetApp().dark_mode();
    const auto chrome = m_preset_filters->GetParent()->GetBackgroundColour();
    m_preset_filters->SetBackgroundColour(chrome);
    m_preset_filters->Refresh();
    for (wxWindow* child : m_preset_filters->GetChildren()) {
        if (auto* label = dynamic_cast<wxStaticText*>(child)) {
            label->SetBackgroundColour(chrome);
            label->SetForegroundColour(wxColour(dark ? "#B2BAC6" : "#20232D"));
            label->SetFont(Label::Body_14);
        }
        child->Refresh();
    }
    rescale_preset_filters();
}

void Tab::show_preset_editor_controls(bool show)
{
    const auto chrome = m_static_title->GetParent()->GetBackgroundColour();
    m_static_title->SetBackgroundColour(chrome);
    m_mode_view->SetBackgroundColour(chrome);
    m_static_title->Show(show);
    m_mode_view->Show(show);
    m_preset_filters->Show(show);
    const wxSize toggle_size = m_mode_view->FromDIP(wxSize(34, 18));
    m_mode_view->SetMinSize(toggle_size);
    m_mode_view->InvalidateBestSize();
    m_mode_view->SetSize(toggle_size);
    if (show)
        m_mode_view->Refresh(false);
    const bool dark = wxGetApp().dark_mode();
    m_static_title->SetForegroundColour(wxColour(dark ? "#DBDBDB" : "#20232D"));
    m_search_input->SetFont(dark ? Label::Body_12 : Label::Body_13);
}

wxSizer* Tab::description_line_widget(wxWindow* parent, ogStaticText* *StaticText, wxString text /*= wxEmptyString*/)
{
    *StaticText = new ogStaticText(parent, text);

//	auto font = (new wxSystemSettings)->GetFont(wxSYS_DEFAULT_GUI_FONT);
    (*StaticText)->SetFont(wxGetApp().normal_font());

    auto sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(*StaticText, 1, wxEXPAND|wxALL, 0);
    return sizer;
}

bool Tab::saved_preset_is_dirty() const { return m_presets->saved_is_dirty(); }
void Tab::update_saved_preset_from_current_preset() { m_presets->update_saved_preset_from_current_preset(); }
bool Tab::current_preset_is_dirty() const { return m_presets->current_is_dirty(); }

void TabPrinter::build()
{
    m_presets = &m_preset_bundle->printers;
    m_printer_technology = m_presets->get_selected_preset().printer_technology();

    // For DiffPresetDialog we use options list which is saved in Searcher class.
    // Options for the Searcher is added in the moment of pages creation.
    // So, build first of all printer pages for non-selected printer technology...
    //std::string def_preset_name = "- default " + std::string(m_printer_technology == ptSLA ? "FFF" : "SLA") + " -";
    std::string def_preset_name = "Default Printer";
    m_config = &m_presets->find_preset(def_preset_name)->config;
    m_printer_technology == ptSLA ? build_fff() : build_sla();
    if (m_printer_technology == ptSLA)
        m_extruders_count_old = 0;// revert this value

    // ... and than for selected printer technology
    load_initial_data();
    m_printer_technology == ptSLA ? build_sla() : build_fff();
}

void TabPrinter::build_fff()
{
    if (!m_pages.empty())
        m_pages.resize(0);
    // to avoid redundant memory allocation / deallocation during extruders count changing
    m_pages.reserve(30);

    auto   *nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"));
    m_initial_extruders_count = m_extruders_count = nozzle_diameter->values.size();
    // BBS
    //wxGetApp().obj_list()->update_objects_list_filament_column(m_initial_extruders_count);

    const Preset* parent_preset = m_printer_technology == ptSLA ? nullptr // just for first build, if SLA printer preset is selected
                                  : m_presets->get_selected_preset_parent();
    m_sys_extruders_count = parent_preset == nullptr ? 0 :
            static_cast<const ConfigOptionFloats*>(parent_preset->config.option("nozzle_diameter"))->values.size();

    auto page = add_options_page(L("Basic information"), "custom-gcode_object-info"); // ORCA: icon only visible on placeholders
    auto optgroup = page->new_optgroup(L("Printable space"), "param_printable_space");

        create_line_with_widget(optgroup.get(), "printable_area", "custom-svg-and-png-bed-textures_124612", [this](wxWindow* parent) {
           return 	create_bed_shape_widget(parent);
        });
        Option option = optgroup->get_option("bed_exclude_area");
        option.opt.full_width = true;
        optgroup->append_single_option_line(option);
        // optgroup->append_single_option_line("printable_area");
        optgroup->append_single_option_line("printable_height");
        optgroup->append_single_option_line("support_multi_bed_types","bed-types");
        optgroup->append_single_option_line("best_object_pos");
        optgroup->append_single_option_line("z_offset");
        optgroup->append_single_option_line("preferred_orientation");

        // ConfigOptionDef def;
        //    def.type =  coInt,
        //    def.set_default_value(new ConfigOptionInt(1));
        //    def.label = L("Extruders");
        //    def.tooltip = L("Number of extruders of the printer.");
        //    def.min = 1;
        //    def.max = 256;
        //    //BBS
        //    def.mode = comDevelop;
        // Option option(def, "extruders_count");
        // optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Advanced"), L"param_advanced");
        optgroup->append_single_option_line("printer_structure");
        optgroup->append_single_option_line("gcode_flavor");
        optgroup->append_single_option_line("pellet_modded_printer", "pellet-flow-coefficient");
        optgroup->append_single_option_line("bbl_use_printhost");
        optgroup->append_single_option_line("disable_m73");
       
        option = optgroup->get_option("thumbnails");
        option.opt.full_width = true;
        optgroup->append_single_option_line(option, "thumbnails");
        // optgroup->append_single_option_line("thumbnails_format", "thumbnails");
        optgroup->m_on_change = [this](t_config_option_key opt_key, boost::any value) {
            wxTheApp->CallAfter([this, opt_key, value]() {
                if (opt_key == "thumbnails" && m_config->has("thumbnails_format")) {
                    // to backward compatibility we need to update "thumbnails_format" from new "thumbnails"
                    const std::string val = boost::any_cast<std::string>(value);
                    if (!value.empty()) {
                        auto [thumbnails_list, errors] = GCodeThumbnails::make_and_check_thumbnail_list(val);

                        if (errors != enum_bitmask<ThumbnailError>()) {
                            // TRN: First argument is parameter name, the second one is the value.
                            std::string error_str = format(_u8L("Invalid value provided for parameter %1%: %2%"), "thumbnails", val);
                            error_str += GCodeThumbnails::get_error_string(errors);
                            InfoDialog(parent(), _L("G-code flavor is switched"), from_u8(error_str)).ShowModal();
                        }

                        if (!thumbnails_list.empty()) {
                            GCodeThumbnailsFormat old_format = GCodeThumbnailsFormat(m_config->option("thumbnails_format")->getInt());
                            GCodeThumbnailsFormat new_format = thumbnails_list.begin()->first;
                            if (old_format != new_format) {
                                DynamicPrintConfig new_conf = *m_config;

                                auto* opt = m_config->option("thumbnails_format")->clone();
                                opt->setInt(int(new_format));
                                new_conf.set_key_value("thumbnails_format", opt);

                                load_config(new_conf);
                            }
                        }
                    }
                }

                update_dirty();
                on_value_change(opt_key, value);
            });
        };

        optgroup->append_single_option_line("use_relative_e_distances");
        optgroup->append_single_option_line("use_firmware_retraction");
        // optgroup->append_single_option_line("spaghetti_detector");
        optgroup->append_single_option_line("machine_load_filament_time");
        optgroup->append_single_option_line("machine_unload_filament_time");
        optgroup->append_single_option_line("machine_tool_change_time");
        optgroup->append_single_option_line("time_cost");
        optgroup->append_single_option_line("bed_temperature_mode");
        //optgroup->append_single_option_line("machine_is_belt");
        optgroup->append_single_option_line("flush_box_first_clean_length");
        optgroup->append_single_option_line("flush_box_need_clean_length");
        optgroup->append_single_option_line("flush_box_need_clean_length_max");
        optgroup->append_single_option_line("multicolor_method");
        optgroup  = page->new_optgroup(L("Cooling Fan"), "param_cooling_fan");
        Line line = Line{ L("Fan speed-up time"), optgroup->get_option("fan_speedup_time").opt.tooltip };
        line.append_option(optgroup->get_option("fan_speedup_time"));
        line.append_option(optgroup->get_option("fan_speedup_overhangs"));
        optgroup->append_line(line);
        optgroup->append_single_option_line("fan_kickstart");

        optgroup = page->new_optgroup(L("Extruder Clearance"), "param_extruder_clearence");
        optgroup->append_single_option_line("extruder_clearance_radius");
        optgroup->append_single_option_line("extruder_clearance_height_to_rod");
        optgroup->append_single_option_line("extruder_clearance_height_to_lid");

        optgroup = page->new_optgroup(L("Adaptive bed mesh"), "param_adaptive_mesh");
        optgroup->append_single_option_line("bed_mesh_min", "adaptive-bed-mesh");
        optgroup->append_single_option_line("bed_mesh_max", "adaptive-bed-mesh");
        optgroup->append_single_option_line("bed_mesh_probe_distance", "adaptive-bed-mesh");
        optgroup->append_single_option_line("adaptive_bed_mesh_margin", "adaptive-bed-mesh");

        optgroup = page->new_optgroup(L("Accessory"), "param_accessory");
        optgroup->append_single_option_line("nozzle_hrc");
        optgroup->append_single_option_line("auxiliary_fan", "auxiliary-fan");
        optgroup->append_single_option_line("support_chamber_temp_control", "chamber-temperature");
        optgroup->append_single_option_line("support_air_filtration", "air-filtration");
        optgroup->append_single_option_line("machine_LED_light_exist");
        optgroup->append_single_option_line("machine_platform_motion_enable");
        optgroup->append_single_option_line("machine_ptc_exist");

        auto edit_custom_gcode_fn = [this](const t_config_option_key& opt_key) { edit_custom_gcode(opt_key); };

    const int gcode_field_height = 15; // 150
    const int notes_field_height = 25; // 250
    page = add_options_page(L("Machine gcode"), "custom-gcode_gcode"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Machine start G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("machine_start_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Machine end G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("machine_end_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

        optgroup              = page->new_optgroup(L("Printing by object G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, optgroup](const t_config_option_key &opt_key, const boost::any &value) {
            validate_custom_gcode_cb(this, optgroup, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option                = optgroup->get_option("printing_by_object_gcode");
        option.opt.full_width = true;
        option.opt.is_code    = true;
        option.opt.height     = gcode_field_height; // 150;
        optgroup->append_single_option_line(option);
        
        
        optgroup = page->new_optgroup(L("Before layer change G-code"),"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("before_layer_change_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Layer change G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("layer_change_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);
        
        optgroup = page->new_optgroup(L("Time lapse G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("time_lapse_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Change filament G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("change_filament_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Time flush"), L"param_gcode");
        optgroup->append_single_option_line("time_flush_interval");

        optgroup = page->new_optgroup(L("Time flush G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("time_flush_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Change extrusion role G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key &opt_key, const boost::any &value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("change_extrusion_role_gcode");
        option.opt.full_width = true;
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Pause G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("machine_pause_gcode");
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

        optgroup = page->new_optgroup(L("Template Custom G-code"), L"param_gcode", 0);
        optgroup->m_on_change = [this, &optgroup_title = optgroup->title](const t_config_option_key& opt_key, const boost::any& value) {
            validate_custom_gcode_cb(this, optgroup_title, opt_key, value);
        };
        optgroup->edit_custom_gcode = edit_custom_gcode_fn;
        option = optgroup->get_option("template_custom_gcode");
        option.opt.is_code = true;
        option.opt.height = gcode_field_height;//150;
        optgroup->append_single_option_line(option);

    page = add_options_page(L("Notes"), "custom-gcode_note"); // ORCA: icon only visible on placeholders
        optgroup = page->new_optgroup(L("Notes"), "note", 0);
        option = optgroup->get_option("printer_notes");
        option.opt.full_width = true;
        option.opt.height = notes_field_height;//250;
        optgroup->append_single_option_line(option);
#if 0
    //page = add_options_page(L("Dependencies"), "advanced");
    //    optgroup = page->new_optgroup(L("Profile dependencies"));

    //    build_preset_description_line(optgroup.get());
#endif
    build_unregular_pages(true);
}

void TabPrinter::build_sla()
{
    //if (!m_pages.empty())
    //    m_pages.resize(0);
    //auto page = add_options_page(L("General"), "printer");
    //auto optgroup = page->new_optgroup(L("Size and coordinates"));

    //create_line_with_widget(optgroup.get(), "printable_area", "custom-svg-and-png-bed-textures_124612", [this](wxWindow* parent) {
    //    return 	create_bed_shape_widget(parent);
    //});
    //optgroup->append_single_option_line("printable_height");

    //optgroup = page->new_optgroup(L("Display"));
    //optgroup->append_single_option_line("display_width");
    //optgroup->append_single_option_line("display_height");

    //auto option = optgroup->get_option("display_pixels_x");
    //Line line = { option.opt.full_label, "" };
    //line.append_option(option);
    //line.append_option(optgroup->get_option("display_pixels_y"));
    //optgroup->append_line(line);
    //optgroup->append_single_option_line("display_orientation");

    //// FIXME: This should be on one line in the UI
    //optgroup->append_single_option_line("display_mirror_x");
    //optgroup->append_single_option_line("display_mirror_y");

    //optgroup = page->new_optgroup(L("Tilt"));
    //line = { L("Tilt time"), "" };
    //line.append_option(optgroup->get_option("fast_tilt_time"));
    //line.append_option(optgroup->get_option("slow_tilt_time"));
    //optgroup->append_line(line);
    //optgroup->append_single_option_line("area_fill");

    //optgroup = page->new_optgroup(L("Corrections"));
    //line = Line{ m_config->def()->get("relative_correction")->full_label, "" };
    //for (auto& axis : { "X", "Y", "Z" }) {
    //    auto opt = optgroup->get_option(std::string("relative_correction_") + char(std::tolower(axis[0])));
    //    opt.opt.label = axis;
    //    line.append_option(opt);
    //}
    //optgroup->append_line(line);
    //optgroup->append_single_option_line("absolute_correction");
    //optgroup->append_single_option_line("elefant_foot_compensation");
    //optgroup->append_single_option_line("elefant_foot_min_width");
    //optgroup->append_single_option_line("gamma_correction");
    //
    //optgroup = page->new_optgroup(L("Exposure"));
    //optgroup->append_single_option_line("min_exposure_time");
    //optgroup->append_single_option_line("max_exposure_time");
    //optgroup->append_single_option_line("min_initial_exposure_time");
    //optgroup->append_single_option_line("max_initial_exposure_time");

    //page = add_options_page(L("Dependencies"), "wrench.png");
    //optgroup = page->new_optgroup(L("Profile dependencies"));

    //build_preset_description_line(optgroup.get());
}


void TabPrinter::extruders_count_changed(size_t extruders_count)
{
    bool is_count_changed = false;
    if (m_extruders_count != extruders_count) {
        const size_t old_extruders_count = m_extruders_count;
        auto& printer = m_preset_bundle->printers.get_edited_preset();
        try {
            printer.set_num_extruders(extruders_count);
        } catch (const ConfigurationError& error) {
            if (Field* field = get_field("extruders_count"))
                field->set_value(int(old_extruders_count), false);
            MessageDialog dialog(m_parent, wxString::FromUTF8(error.what()), _L("Error"), wxOK | wxICON_ERROR);
            dialog.ShowModal();
            return;
        }
        m_extruders_count = extruders_count;
        m_preset_bundle->migrate_flush_volume_matrix_for_nozzle_count_change(old_extruders_count, extruders_count);
        m_preset_bundle->update_multi_material_filament_presets();
        is_count_changed = true;
    }
    ////add test  Orca: support multi tool
    else if (m_extruders_count == 1 &&
             m_preset_bundle->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values.size()>1)
        m_preset_bundle->update_multi_material_filament_presets();

    /* This function should be call in any case because of correct updating/rebuilding
     * of unregular pages of a Printer Settings
     */
    build_unregular_pages();

    if (is_count_changed) {
        on_value_change("extruders_count", extruders_count);
        // BBS
        //wxGetApp().obj_list()->update_objects_list_filament_column(extruders_count);
    }
}

void TabPrinter::append_option_line(ConfigOptionsGroupShp optgroup, const std::string opt_key)
{
    const bool per_nozzle = m_printer_technology == ptFFF && m_config != nullptr &&
        printer_uses_motion_variant_fields(*m_config);
    // Structured nozzle printers use the same inline control as Process settings.
    // Legacy printers keep their existing single-value or Normal/Silent layout.
    auto option = optgroup->get_option(opt_key, per_nozzle ? -1 : 0);
    if (per_nozzle)
        option.opt.gui_type = ConfigOptionDef::GUIType::multi_variant;
    auto line = Line{ option.opt.full_label, "" };
    line.append_option(option);
    if (!per_nozzle && (m_use_silent_mode
        || m_printer_technology == ptSLA // just for first build, if SLA printer preset is selected
        ))
        line.append_option(optgroup->get_option(opt_key, 1));
    optgroup->append_line(line);
}

PageShp TabPrinter::build_kinematics_page()
{
    auto page = add_options_page(L("Motion ability"), "custom-gcode_motion", true); // ORCA: icon only visible on placeholders

    if (m_use_silent_mode && !printer_uses_motion_variant_fields(*m_config)) {
        // Legend for OptionsGroups
        auto optgroup = page->new_optgroup("");
        auto line = Line{ "", "" };

        ConfigOptionDef def;
        def.type = coString;
        def.width = Field::def_width();
        def.gui_type = ConfigOptionDef::GUIType::legend;
        def.mode = comDevelop;
        //def.tooltip = L("Values in this column are for Normal mode");
        def.set_default_value(new ConfigOptionString{ _(L("Normal")).ToUTF8().data() });

        auto option = Option(def, "full_power_legend");
        line.append_option(option);

        //def.tooltip = L("Values in this column are for Stealth mode");
        def.set_default_value(new ConfigOptionString{ _(L("Silent")).ToUTF8().data() });
        option = Option(def, "silent_legend");
        line.append_option(option);

        optgroup->append_line(line);
    }
    auto optgroup = page->new_optgroup(L("Advanced"), "param_advanced");
    optgroup->append_single_option_line("emit_machine_limits_to_gcode");

    const std::vector<std::string> speed_axes{
        "machine_max_speed_x",
        "machine_max_speed_y",
        "machine_max_speed_z",
        "machine_max_speed_e"
    };
    optgroup = page->new_optgroup(L("Speed limitation"), "param_speed");
        for (const std::string &speed_axis : speed_axes)	{
            append_option_line(optgroup, speed_axis);
        }

    const std::vector<std::string> axes{ "x", "y", "z", "e" };
        optgroup = page->new_optgroup(L("Acceleration limitation"), "param_acceleration");
        for (const std::string &axis : axes)	{
            append_option_line(optgroup, "machine_max_acceleration_" + axis);
        }
        append_option_line(optgroup, "machine_max_acceleration_extruding");
        append_option_line(optgroup, "machine_max_acceleration_retracting");
        append_option_line(optgroup, "machine_max_acceleration_travel");

        optgroup = page->new_optgroup(L("Jerk limitation"), "param_jerk");
        for (const std::string &axis : axes)	{
            append_option_line(optgroup, "machine_max_jerk_" + axis);
        }

    //optgroup = page->new_optgroup(L("Minimum feedrates"));
    //    append_option_line(optgroup, "machine_min_extruding_rate");
    //    append_option_line(optgroup, "machine_min_travel_rate");

    return page;
}

/* Previous name build_extruder_pages().
 *
 * This function was renamed because of now it implements not just an extruder pages building,
 * but "Motion ability" and "Single extruder MM setup" too
 * (These pages can changes according to the another values of a current preset)
 * */
void TabPrinter::build_unregular_pages(bool from_initial_build/* = false*/)
{
    size_t		n_before_extruders = 2;			//	Count of pages before Extruder pages
    auto        flavor = m_config->option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")->value;
    bool		is_marlin_flavor = (flavor == gcfMarlinLegacy || flavor == gcfMarlinFirmware || flavor == gcfKlipper || flavor == gcfRepRapFirmware);

    /* ! Freeze/Thaw in this function is needed to avoid call OnPaint() for erased pages
     * and be cause of application crash, when try to change Preset in moment,
     * when one of unregular pages is selected.
     *  */
    Freeze();

    // Add/delete Kinematics page according to is_marlin_flavor
    if (m_rebuild_kinematics_page && m_active_page != nullptr &&
        m_active_page->title().find(L("Motion ability")) != std::string::npos) {
        m_active_page->clear();
        m_parent->clear_page();
        m_active_page = nullptr;
    }
    size_t existed_page = 0;
    for (size_t i = n_before_extruders; i < m_pages.size(); ++i) // first make sure it's not there already
        if (m_pages[i]->title().find(L("Motion ability")) != std::string::npos) {
            if (m_rebuild_kinematics_page)
                m_pages.erase(m_pages.begin() + i);
            else
                existed_page = i;
            break;
        }

    if (existed_page < n_before_extruders && (is_marlin_flavor || from_initial_build)) {
        auto page = build_kinematics_page();
        if (from_initial_build && !is_marlin_flavor)
            page->clear();
        else
            m_pages.insert(m_pages.begin() + n_before_extruders, page);
    }
    m_rebuild_kinematics_page = false;

if (is_marlin_flavor)
    n_before_extruders++;
    size_t		n_after_single_extruder_MM = 2; //	Count of pages after single_extruder_multi_material page

    if (from_initial_build) {
        // create a page, but pretend it's an extruder page, so we can add it to m_pages ourselves
        auto page     = add_options_page(L("Multimaterial"), "custom-gcode_multi_material", true); // ORCA: icon only visible on placeholders
        auto optgroup = page->new_optgroup(L("Single extruder multimaterial setup"), "param_multi_material");
        optgroup->append_single_option_line("single_extruder_multi_material", "semm");
        ConfigOptionDef def;
        def.type    = coInt, def.set_default_value(new ConfigOptionInt((int) m_extruders_count));
        def.label   = L("Extruders");
        def.tooltip = L("Number of extruders of the printer.");
        def.min     = 1;
        def.max     = MAXIMUM_EXTRUDER_NUMBER;
        def.mode    = comAdvanced;
        Option option(def, "extruders_count");
        optgroup->append_single_option_line(option);

        // Orca: rebuild missed extruder pages
        optgroup->m_on_change = [this, optgroup_wk = ConfigOptionsGroupWkp(optgroup)](t_config_option_key opt_key, boost::any value) {
            auto optgroup_sh = optgroup_wk.lock();
            if (!optgroup_sh)
                return;

            // optgroup->get_value() return int for def.type == coInt,
            // Thus, there should be boost::any_cast<int> !
            // Otherwise, boost::any_cast<size_t> causes an "unhandled unknown exception"
            size_t extruders_count = size_t(boost::any_cast<int>(optgroup_sh->get_value("extruders_count")));
            wxTheApp->CallAfter([this, opt_key, value, extruders_count]() {
                if (opt_key == "extruders_count" || opt_key == "single_extruder_multi_material") {
                    extruders_count_changed(extruders_count);
                    init_options_list(); // m_options_list should be updated before UI updating
                    update_dirty();
                    if (opt_key == "single_extruder_multi_material") { // the single_extruder_multimaterial was added to force pages
                        on_value_change(opt_key, value);                      // rebuild - let's make sure the on_value_change is not skipped

                        if (boost::any_cast<bool>(value) && m_extruders_count > 1) {
                            SuppressBackgroundProcessingUpdate sbpu;

// Orca: we use a different logic here. If SEMM is enabled, we set extruder count to 1.
#if 1
                            extruders_count_changed(1);
#else

                            std::vector<double> nozzle_diameters =
                                static_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"))->values;
                            const double frst_diam = nozzle_diameters[0];

                            for (auto cur_diam : nozzle_diameters) {
                                // if value is differs from first nozzle diameter value
                                if (fabs(cur_diam - frst_diam) > EPSILON) {
                                    const wxString msg_text = _(
                                        L("Single Extruder Multi Material is selected, \n"
                                          "and all extruders must have the same diameter.\n"
                                          "Do you want to change the diameter for all extruders to first extruder nozzle diameter value?"));
                                    MessageDialog dialog(parent(), msg_text, _(L("Nozzle diameter")), wxICON_WARNING | wxYES_NO);

                                    DynamicPrintConfig new_conf = *m_config;
                                    if (dialog.ShowModal() == wxID_YES) {
                                        for (size_t i = 1; i < nozzle_diameters.size(); i++)
                                            nozzle_diameters[i] = frst_diam;

                                        new_conf.set_key_value("nozzle_diameter", new ConfigOptionFloats(nozzle_diameters));
                                    } else
                                        new_conf.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));

                                    load_config(new_conf);
                                    break;
                                }
                            }
#endif
                        }

                        m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
                        // Upadte related comboboxes on Sidebar and Tabs
                        Sidebar& sidebar = wxGetApp().plater()->sidebar();
                        for (const Preset::Type& type : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT}) {
                            sidebar.update_presets(type);
                            wxGetApp().get_tab(type)->update_tab_ui();
                        }
                    }
                }
                else {
                    update_dirty();
                    on_value_change(opt_key, value);
                }
            });
        };
        optgroup->append_single_option_line("manual_filament_change", "semm#manual-filament-change");

        optgroup = page->new_optgroup(L("Wipe tower"), "param_tower");
        optgroup->append_single_option_line("purge_in_prime_tower", "semm");
        optgroup->append_single_option_line("prime_tower_toolchange_at_start", "semm");
        optgroup->append_single_option_line("enable_filament_ramming", "semm");
        optgroup->append_single_option_line("prime_tower_position_type", "semm");


        optgroup = page->new_optgroup(L("Single extruder multimaterial parameters"), "param_settings");
        optgroup->append_single_option_line("cooling_tube_retraction", "semm");
        optgroup->append_single_option_line("cooling_tube_length", "semm");
        optgroup->append_single_option_line("parking_pos_retraction", "semm");
        optgroup->append_single_option_line("extra_loading_move", "semm");
        optgroup->append_single_option_line("high_current_on_filament_swap", "semm");
        m_pages.insert(m_pages.end() - n_after_single_extruder_MM, page);
    }

    // Extruder pages keep the control type they were built with. When a
    // single-extruder preset is changed to a multi-extruder nozzle-variant
    // preset (or vice versa), reusing Extruder 1 would otherwise leave it as
    // a numeric nozzle-diameter field while newly added pages use comboboxes.
    PrinterNozzleVariantUiState& nozzle_variant_state = printer_nozzle_variant_ui_state(this);
    const bool uses_nozzle_variant_selector = printer_uses_nozzle_variant_selector(*m_config);
    const bool shared_page = printer_uses_shared_extruder_page(*m_config);
    if (nozzle_variant_state.page_mode_initialized &&
        (nozzle_variant_state.pages_use_variant_selector != uses_nozzle_variant_selector ||
         nozzle_variant_state.shared_page != shared_page ||
         (shared_page && nozzle_variant_state.diameter_field_count != m_extruders_count))) {
        if (m_active_page != nullptr && (m_active_page->title() == L("Extruder") || m_active_page->title().StartsWith("Extruder "))) {
            m_active_page->clear();
            m_parent->clear_page();
            m_active_page = nullptr;
        }
        m_pages.erase(std::remove_if(m_pages.begin(), m_pages.end(), [](const PageShp& page) {
            return page != nullptr && (page->title() == L("Extruder") || page->title().StartsWith("Extruder "));
        }), m_pages.end());
        m_extruders_count_old = 0;
        nozzle_variant_state.extruders.clear();
    }
    nozzle_variant_state.shared_page = shared_page;
    nozzle_variant_state.diameter_field_count = shared_page ? m_extruders_count : 0;
    nozzle_variant_state.page_mode_initialized = true;
    nozzle_variant_state.pages_use_variant_selector = uses_nozzle_variant_selector;
    nozzle_variant_state.motion_fields_per_nozzle = printer_uses_motion_variant_fields(*m_config);

    // Only the page count changes. Hardware and filament mapping still use all physical positions.
    const size_t page_count = shared_page ? 1 : m_extruders_count;
    for (auto extruder_idx = m_extruders_count_old; extruder_idx < page_count; ++extruder_idx) {
        const wxString page_name = shared_page ? wxString(L("Extruder")) : wxString::Format("Extruder %d", int(extruder_idx + 1));
        bool page_exist = false;
        for (auto page_temp : m_pages) {
            if (page_temp->title() == page_name) {
                page_exist = true;
                break;
            }
        }

        if (!page_exist)
        {
            //# build page
            //const wxString& page_name = wxString::Format("Extruder %d", int(extruder_idx + 1));
            auto page = add_options_page(page_name, "custom-gcode_extruder", true); // ORCA: icon only visible on placeholders
            m_pages.insert(m_pages.begin() + n_before_extruders + extruder_idx, page);

            if (shared_page) {
                auto header = page->new_optgroup(L("Basic information"), L"param_extruder_size");
                append_extruder_type_selector(this, header);
            }
            auto optgroup = page->new_optgroup(L("Size"), L"param_extruder_size");
            if (!shared_page) {
                if (printer_uses_nozzle_variant_selector(*m_config)) {
                    const ConfigOptionDef* nozzle_def = m_config->def()->get("nozzle_diameter");
                    if (nozzle_def != nullptr) {
                        Line line{_(nozzle_def->label), _(nozzle_def->tooltip)};
                        // A widget line with an Option is still rendered as a
                        // normal Field by OG_CustomCtrl. Since this selector is
                        // project state rather than a printer config Field,
                        // render the complete row ourselves.
                        line.full_width = 1;
                        const wxString label_text = _(nozzle_def->label);
                        const wxString label_tooltip = _(nozzle_def->tooltip);
                        const int label_width = int(optgroup->label_width);
                        line.widget = [this, extruder_idx, label_text, label_tooltip, label_width](wxWindow* parent) {
                            auto* row_sizer = new wxBoxSizer(wxHORIZONTAL);
                            auto* label = new wxStaticText(
                                parent, wxID_ANY, label_text, wxDefaultPosition,
                                wxSize(label_width * wxGetApp().em_unit(), -1));
                            label->SetFont(wxGetApp().normal_font());
                            if (!label_tooltip.empty())
                                label->SetToolTip(label_tooltip);
                            wxGetApp().UpdateDarkUI(label);
                            bind_settings_label_background(*label);

                            const wxSize field_size(
                                Field::def_width_wider() * wxGetApp().em_unit(), wxDefaultCoord);
                            ComboBox* combo = new ComboBox(
                                parent, wxID_ANY, wxEmptyString, wxDefaultPosition,
                                field_size,
                                0, nullptr, wxCB_READONLY);
                            combo->SetFont(Label::Body_14);
                            combo->GetDropDown().SetUseContentWidth(true);
                            combo->EnableAutoPopupDirection();

                            PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(this);
                            if (state.extruders.size() < m_extruders_count)
                                state.extruders.resize(m_extruders_count);
                            state.extruders[size_t(extruder_idx)].combo = combo;

                            combo->Bind(wxEVT_COMBOBOX, [this, extruder_idx, combo](wxCommandEvent& event) {
                                PrinterNozzleVariantUiState& current_state = printer_nozzle_variant_ui_state(this);
                                if (current_state.updating || size_t(extruder_idx) >= current_state.extruders.size()) {
                                    event.StopPropagation();
                                    return;
                                }
                                const int selection = combo->GetSelection();
                                const auto& variants = current_state.extruders[size_t(extruder_idx)].variants;
                                if (selection < 0 || size_t(selection) >= variants.size()) {
                                    refresh_nozzle_variant_ui(false);
                                    event.StopPropagation();
                                    return;
                                }
                                const int target_variant = variants[size_t(selection)].variant_index;
                                wxGetApp().CallAfter([this, extruder_idx, target_variant]() {
                                    if (!apply_nozzle_variant_change(this, int(extruder_idx), target_variant))
                                        refresh_nozzle_variant_ui(false);
                                });
                                event.StopPropagation();
                            });
                            combo->Bind(wxEVT_DESTROY, [this, extruder_idx, combo](wxWindowDestroyEvent& event) {
                                PrinterNozzleVariantUiState& current_state = printer_nozzle_variant_ui_state(this);
                                if (size_t(extruder_idx) < current_state.extruders.size() &&
                                    current_state.extruders[size_t(extruder_idx)].combo == combo)
                                    current_state.extruders[size_t(extruder_idx)].combo = nullptr;
                                event.Skip();
                            });

                            refresh_nozzle_variant_ui(false);
                            row_sizer->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT,
                                           wxGetApp().em_unit());
                            row_sizer->Add(combo, 0, wxALIGN_CENTER_VERTICAL);
                            row_sizer->AddStretchSpacer(1);
                            return row_sizer;
                        };
                        optgroup->append_line(line);
                    }
                } else {
                    optgroup->append_single_option_line("nozzle_diameter", "", extruder_idx);
                }
                optgroup->append_single_option_line("nozzle_volume", "", extruder_idx);
                optgroup->append_single_option_line("nozzle_type", "", extruder_idx);

                optgroup->m_on_change = [this, extruder_idx](const t_config_option_key& opt_key, boost::any value)
                {
                    bool is_SEMM = m_config->opt_bool("single_extruder_multi_material");
                    if (is_SEMM && m_extruders_count > 1 && opt_key.find_first_of("nozzle_diameter") != std::string::npos)
                    {
                        SuppressBackgroundProcessingUpdate sbpu;
                        const double new_nd = boost::any_cast<double>(value);
                        std::vector<double> nozzle_diameters = static_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"))->values;

                        // if value was changed
                        if (fabs(nozzle_diameters[extruder_idx == 0 ? 1 : 0] - new_nd) > EPSILON)
                        {
                            const wxString msg_text = _(L("This is a single extruder multi-material printer, diameters of all extruders "
                                "will be set to the new value. Do you want to proceed?"));
                            //wxMessageDialog dialog(parent(), msg_text, _(L("Nozzle diameter")), wxICON_WARNING | wxYES_NO);
                            MessageDialog dialog(parent(), msg_text, _(L("Nozzle diameter")), wxICON_WARNING | wxYES_NO);

                            DynamicPrintConfig new_conf = *m_config;
                            if (dialog.ShowModal() == wxID_YES) {
                                for (size_t i = 0; i < nozzle_diameters.size(); i++) {
                                    if (i == extruder_idx)
                                        continue;
                                    nozzle_diameters[i] = new_nd;
                                }
                            }
                            else
                                nozzle_diameters[extruder_idx] = nozzle_diameters[extruder_idx == 0 ? 1 : 0];

                            new_conf.set_key_value("nozzle_diameter", new ConfigOptionFloats(nozzle_diameters));
                            load_config(new_conf);
                        }
                    }

                    update_dirty();
                    update();
                };

            } else {
                // Physical diameters are independent, even when several nozzles share a parameter type.
                for (size_t slot = 0; slot < m_extruders_count; ++slot) {
                    auto option = optgroup->get_option("nozzle_diameter", int(slot));
                    option.opt.mode = comSimple;
                    option.opt.min = EPSILON;
                    auto line = optgroup->create_single_option_line(option);
                    if (m_extruders_count > 1)
                        line.label += wxString::Format(" %d", int(slot + 1));
                    line.toggle_visible = can_edit_single_nozzle_diameters(*m_preset_bundle);
                    optgroup->append_line(line);
                }
                optgroup->m_on_before_change = [this](const std::string& id, const boost::any&) {
                    const auto& state = printer_nozzle_variant_ui_state(this);
                    const auto [key, slot] = split_process_variant_option_id(id);
                    if (key != "nozzle_diameter")
                        return false;
                    return state.updating || !state.configuration_error.empty() || !state.shared_page ||
                           slot < 0 || size_t(slot) >= m_extruders_count ||
                           !can_edit_single_nozzle_diameters(*m_preset_bundle);
                };
                optgroup->append_single_option_line("nozzle_volume", "", extruder_idx);
                optgroup = page->new_optgroup(L("Position"), L"param_position");
                optgroup->append_single_option_line("extruder_offset", "", extruder_idx);
                optgroup->append_single_option_line("nozzle_type", "", extruder_idx);
                optgroup->m_on_before_change = [this](const std::string& id, const boost::any& value) {
                    const auto& state = printer_nozzle_variant_ui_state(this);
                    // Material is a read-only summary. Reject stale edits from another printer page.
                    return state.updating || !state.configuration_error.empty() ||
                           !m_config || !printer_uses_shared_extruder_page(*m_config) ||
                           split_process_variant_option_id(id).first != "extruder_offset" || value.type() != typeid(std::vector<Vec2d>);
                };
            }

            optgroup = page->new_optgroup(L("Layer height limits"), L"param_layer_height");
            optgroup->append_single_option_line("min_layer_height", "", extruder_idx);
            optgroup->append_single_option_line("max_layer_height", "", extruder_idx);

            if (!shared_page) {
                optgroup = page->new_optgroup(L("Position"), L"param_position");
                optgroup->append_single_option_line("extruder_offset", "", extruder_idx);
            }

            //BBS: don't show retract related config menu in machine page
            optgroup = page->new_optgroup(L("Retraction"), L"param_retraction");
            optgroup->append_single_option_line("retraction_length", "", extruder_idx);
            optgroup->append_single_option_line("retract_restart_extra", "", extruder_idx);
            optgroup->append_single_option_line("z_hop", "", extruder_idx);
            optgroup->append_single_option_line("z_hop_types", "", extruder_idx);
                optgroup->append_single_option_line("travel_slope", "", extruder_idx);
            optgroup->append_single_option_line("retraction_speed", "", extruder_idx);
            optgroup->append_single_option_line("deretraction_speed", "", extruder_idx);
            optgroup->append_single_option_line("retraction_minimum_travel", "", extruder_idx);
            optgroup->append_single_option_line("retract_when_changing_layer", "", extruder_idx);
            optgroup->append_single_option_line("wipe", "", extruder_idx);
            optgroup->append_single_option_line("wipe_distance", "", extruder_idx);
            optgroup->append_single_option_line("retract_before_wipe", "", extruder_idx);

            optgroup = page->new_optgroup(L("Lift Z Enforcement"), L"param_extruder_lift_enforcement");
            optgroup->append_single_option_line("retract_lift_above", "", extruder_idx);
            optgroup->append_single_option_line("retract_lift_below", "", extruder_idx);
            optgroup->append_single_option_line("retract_lift_enforce", "", extruder_idx);

            optgroup = page->new_optgroup(L("Retraction when switching material"), L"param_retraction_material_change");
            optgroup->append_single_option_line("retract_length_toolchange", "", extruder_idx);
            optgroup->append_single_option_line("retract_restart_extra_toolchange", "", extruder_idx);
            optgroup->append_single_option_line("no_prime_tower_retract_restart_extra");
            // do not display this params now
            optgroup->append_single_option_line("long_retractions_when_cut", "", extruder_idx);
            optgroup->append_single_option_line("retraction_distances_when_cut", "", extruder_idx);

#if 0
            //optgroup = page->new_optgroup(L("Preview"), -1, true);

            //auto reset_to_filament_color = [this, extruder_idx](wxWindow* parent) {
            //    m_reset_to_filament_color = new ScalableButton(parent, wxID_ANY, "undo", _L("Reset to Filament Color"),
            //                                                   wxDefaultSize, wxDefaultPosition, wxBU_LEFT | wxBU_EXACTFIT, true);
            //    ScalableButton* btn = m_reset_to_filament_color;
            //    btn->SetFont(Slic3r::GUI::wxGetApp().normal_font());
            //    btn->SetSize(btn->GetBestSize());
            //    auto sizer = new wxBoxSizer(wxHORIZONTAL);
            //    sizer->Add(btn);

            //    btn->Bind(wxEVT_BUTTON, [this, extruder_idx](wxCommandEvent& e)
            //    {
            //        std::vector<std::string> colors = static_cast<const ConfigOptionStrings*>(m_config->option("extruder_colour"))->values;
            //        colors[extruder_idx] = "";

            //        DynamicPrintConfig new_conf = *m_config;
            //        new_conf.set_key_value("extruder_colour", new ConfigOptionStrings(colors));
            //        load_config(new_conf);

            //        update_dirty();
            //        update();
            //    });

            //    return sizer;
            //};
            ////BBS
            //Line line = optgroup->create_single_option_line("extruder_colour", "", extruder_idx);
            //line.append_widget(reset_to_filament_color);
            //optgroup->append_line(line);
#endif
    }
}
    // BBS. No extra extruder page for single physical extruder machine
    // # remove extra pages
    if (page_count < m_extruders_count_old)
        m_pages.erase(	m_pages.begin() + n_before_extruders + page_count,
                        m_pages.begin() + n_before_extruders + m_extruders_count_old);

    Thaw();

    m_extruders_count_old = page_count;

    // New pages are activated lazily. Set their source indices now so their
    // fields are constructed from the selected nozzle variant row.
    refresh_nozzle_variant_ui(false);

    if (from_initial_build && m_printer_technology == ptSLA)
        return; // next part of code is no needed to execute at this moment

    rebuild_page_tree();

    // Reload preset pages with current configuration values
    reload_config();

    // apply searcher with current configuration
    apply_searcher();
}

static void update_nozzle_material_summary(Line& line, const DynamicPrintConfig& config, size_t nozzle_count)
{
    line.automatic_value.clear();
    line.context_tooltip.clear();
    const auto* types = config.option<ConfigOptionEnumsGenericNullable>("nozzle_type");
    if (nozzle_count < 2 || !types || types->size() < 2)
        return;
    const auto& stored = types->values;
    const auto end = stored.begin() + std::min(nozzle_count, stored.size());
    if (std::all_of(stored.begin() + 1, end, [&](int type) { return type == stored.front(); }))
        return;

    const auto& labels = line.get_options().front().opt.enum_labels;
    line.automatic_value = _L("Multiple values");
    for (size_t slot = 0; slot < nozzle_count; ++slot) {
        const int type = types->get_at(slot);
        if (slot != 0)
            line.context_tooltip += "\n";
        line.context_tooltip += wxString::Format(_L("Nozzle %d"), int(slot + 1)) + "   " +
                                (type >= 0 && size_t(type) < labels.size() ? _(labels[size_t(type)]) : _L("Undefine"));
    }
}

static int refresh_extruder_page_selection(PrinterNozzleVariantUiState& state, const PresetBundle& bundle)
{
    if (state.diameter_label && state.diameter_value) {
        const wxString diameter = single_nozzle_ui_diameter(bundle);
        state.diameter_value->GetTextCtrl()->ChangeValue(diameter);
        const bool show_summary = !diameter.empty() && !can_edit_single_nozzle_diameters(bundle);
        state.diameter_label->Show(show_summary);
        state.diameter_value->Show(show_summary);
    }

    std::vector<std::pair<int, wxString>> types;
    for (const auto& group : state.motion_groups)
        types.emplace_back(group.config_indices.front(), shared_nozzle_group_label(group, true));
    state.parameter_type.refresh(types);

    // Layer limits still use a physical slot. Match both the selected diameter and type.
    for (const auto& group : state.motion_groups)
        if (group.config_indices.front() == state.parameter_type.selected && !group.physical_extruder_ids.empty())
            return group.physical_extruder_ids.front();
    return -1;
}

void TabPrinter::refresh_nozzle_variant_ui(bool reload_fields)
{
    if (m_config == nullptr || m_preset_bundle == nullptr)
        return;

    PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(this);
    if (state.updating)
        return;
    state.updating = true;
    state.extruders.resize(m_extruders_count);

    const bool shared = has_nozzle_type_parameters(*m_config);
    const bool uses_selector = printer_uses_nozzle_variant_selector(*m_config);
    int layer_height_slot = -1;
    std::vector<int> config_indices(m_extruders_count);
    try {
        if (shared)
            prepare_nozzle_parameter_table_for_editing(*m_config, NozzleParameterTable::Printer, m_config);
        for (size_t physical = 0; physical < m_extruders_count; ++physical)
            config_indices[physical] = printer_nozzle_variant_config_index(*m_config, *m_preset_bundle, int(physical));
        state.motion_groups = uses_selector
            ? current_printer_motion_variant_groups(*m_config, *m_preset_bundle, config_indices)
            : std::vector<ProcessVariantGroup>();
        if (state.shared_page && shared)
            layer_height_slot = refresh_extruder_page_selection(state, *m_preset_bundle);
        state.configuration_error.clear();
    } catch (const ConfigurationError& error) {
        if (state.configuration_error != error.what())
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": " << error.what();
        state.configuration_error = error.what();
        state.motion_groups.clear();
        if (state.shared_page)
            state.parameter_type.refresh({});
        for (const auto& page : m_pages)
            for (const auto& group : page->m_optgroups)
                for (const auto& option : group->opt_map()) {
                    if (!printer_option_uses_nozzle_variant_row(option.second.first) &&
                        !(state.shared_page && option.second.first == "extruder_offset") &&
                        printer_options_with_variant_2.count(option.second.first) == 0)
                        continue;
                    if (state.shared_page && option.second.first == "nozzle_type") {
                        if (Line* line = group->get_line(option.first)) {
                            line->automatic_value.clear();
                            line->context_tooltip.clear();
                        }
                    }
                    if (Field* field = group->get_field(option.first)) {
                        if (auto* multi = dynamic_cast<MultiVariantField*>(field))
                            multi->refresh_layout();
                        else
                            field->set_ui_available(false);
                    }
                }
        state.updating = false;
        return;
    }
    for (const PageShp& page : m_pages) {
        const bool shared_page = state.shared_page && page->title() == L("Extruder");
        const int physical_extruder = shared_page ? layer_height_slot : printer_page_extruder_id(page, m_extruders_count);
        if (!shared_page && physical_extruder < 0)
            continue;

        const int type_row = shared_page ? state.parameter_type.selected : config_indices[size_t(physical_extruder)];
        for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
            for (const auto& mapped_option : group->opt_map()) {
                const auto& key = mapped_option.second.first;
                if (shared_page && key == "nozzle_diameter") {
                    if (Line* line = group->get_line(mapped_option.first))
                        line->toggle_visible = can_edit_single_nozzle_diameters(*m_preset_bundle);
                    continue;
                }
                const bool all_offsets = shared_page && key == "extruder_offset";
                if (printer_option_uses_nozzle_variant_row(key) || all_offsets) {
                    const bool physical = shared &&
                        nozzle_type_parameter_storage(NozzleParameterTable::Printer, key) == NozzleTypeParameterStorage::Physical;
                    int source = physical ? physical_extruder : type_row;
                    if (shared_page && key == "nozzle_type") {
                        if (Line* line = group->get_line(mapped_option.first))
                            update_nozzle_material_summary(*line, *m_config, m_extruders_count);
                        source = -1;
                    }
                    // A negative index binds the entire offset vector in both diameter modes.
                    group->set_config_option_index(mapped_option.first, all_offsets ? -1 : std::max(0, source));
                    if (Field* field = group->get_field(mapped_option.first))
                        field->set_ui_available(all_offsets || source >= 0);
                }
            }
        }

        if (shared_page)
            continue;
        PrinterNozzleVariantUiEntry& entry = state.extruders[size_t(physical_extruder)];
        entry.variants = uses_selector
            ? m_preset_bundle->get_nozzle_variants(size_t(physical_extruder))
            : std::vector<NozzleVariantInfo>();
        if (entry.combo == nullptr)
            continue;

        const NozzleVariantInfo selected = m_preset_bundle->get_selected_nozzle_variant(
            size_t(physical_extruder));
        entry.combo->Freeze();
        entry.combo->Clear();
        int selection = -1;
        for (size_t i = 0; i < entry.variants.size(); ++i) {
            entry.combo->Append(printer_nozzle_variant_label(entry.variants[i]));
            if ((!selected.variant_id.empty() && entry.variants[i].variant_id == selected.variant_id) ||
                (selected.variant_id.empty() &&
                 entry.variants[i].variant_index == selected.variant_index))
                selection = int(i);
        }
        if (selection < 0 && !entry.variants.empty())
            selection = 0;
        entry.combo->SetSelection(selection);
        entry.combo->Enable(!entry.variants.empty());
        entry.combo->Thaw();
    }

    for (const PageShp& page : m_pages) {
        for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
            bool has_motion_variant_field = false;
            for (const auto& mapped_option : group->opt_map()) {
                if (printer_options_with_variant_2.count(mapped_option.second.first) == 0)
                    continue;
                if (auto* multi_variant = dynamic_cast<MultiVariantField*>(
                        group->get_field(mapped_option.first))) {
                    multi_variant->refresh_layout();
                    has_motion_variant_field = true;
                }
            }
            if (has_motion_variant_field)
                group->reload_config();
        }
    }
    state.updating = false;

    if (reload_fields && m_active_page != nullptr) {
        m_active_page->reload_config();
        toggle_options();
        if (state.shared_page && m_active_page->title() == L("Extruder"))
            m_active_page->update_visibility(m_mode, true);
        update_changed_ui();
        m_active_page->refresh();
        m_parent->Layout();
    }
}

bool TabPrinter::sync_motion_nozzle_variant_rows(const std::string& opt_key, int requested_source_index)
{
    if (m_config == nullptr || has_nozzle_type_parameters(*m_config) ||
        printer_options_with_variant_2.count(opt_key) == 0 || !printer_uses_motion_variant_fields(*m_config))
        return false;

    auto* option = dynamic_cast<ConfigOptionVectorBase*>(m_config->option(opt_key, false));
    if (option == nullptr || option->empty())
        return false;

    const PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(this);
    int group_index = -1;
    if (requested_source_index >= 0) {
        for (size_t index = 0; index < state.motion_groups.size(); ++index) {
            const std::vector<size_t> indices = printer_motion_variant_group_source_indices(
                *m_config, state.motion_groups[index], option->size());
            if (std::find(indices.begin(), indices.end(), size_t(requested_source_index)) != indices.end()) {
                group_index = int(index);
                break;
            }
        }
    }
    if (group_index < 0 || group_index >= int(state.motion_groups.size()))
        return false;

    const ProcessVariantGroup& group = state.motion_groups[size_t(group_index)];
    if (group.config_indices.empty())
        return false;
    const size_t source_index = requested_source_index >= 0 && size_t(requested_source_index) < option->size()
        ? size_t(requested_source_index) : size_t(group.config_indices.front()) < option->size()
        ? size_t(group.config_indices.front()) : 0;

    const std::vector<std::string> values_before_sync = option->vserialize();
    std::unique_ptr<ConfigOption> source(option->clone());
    bool changed = false;
    const std::vector<size_t> destination_indices = printer_motion_variant_group_source_indices(
        *m_config, group, option->size());
    for (size_t destination_index : destination_indices) {
        if (destination_index != source_index &&
            values_before_sync[destination_index] != values_before_sync[source_index]) {
            option->set_at(source.get(), destination_index, source_index);
            changed = true;
        }
    }
    return changed;
}

void TabPrinter::on_value_change(const std::string& opt_key, const boost::any& value)
{
    const auto [base_key, source_index] = split_process_variant_option_id(opt_key);
    if (sync_motion_nozzle_variant_rows(base_key, source_index))
        update_dirty();
    Tab::on_value_change(base_key, value);
}

// this gets executed after preset is loaded and before GUI fields are updated
void TabPrinter::on_preset_loaded()
{
    const PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(this);
    const bool selector_mode_changed = state.page_mode_initialized &&
        (state.pages_use_variant_selector != printer_uses_nozzle_variant_selector(*m_config) ||
         state.shared_page != printer_uses_shared_extruder_page(*m_config));
    const bool motion_mode_changed = state.page_mode_initialized &&
        state.motion_fields_per_nozzle != printer_uses_motion_variant_fields(*m_config);
    if (motion_mode_changed)
        m_rebuild_kinematics_page = true;

    auto*  nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(m_config->option("nozzle_diameter"));
    size_t extruders_count = nozzle_diameter->values.size();
    if (m_extruders_count != extruders_count)
    {
        extruders_count_changed(extruders_count);
    }
    else if (selector_mode_changed || motion_mode_changed)
        build_unregular_pages();
    refresh_nozzle_variant_ui(false);
    //build_unregular_pages();
}

void TabPrinter::update_pages()
{
    // update m_pages ONLY if printer technology is changed
    const PrinterTechnology new_printer_technology = m_presets->get_edited_preset().printer_technology();
    if (new_printer_technology == m_printer_technology)
        return;

    //clear all active pages before switching
    clear_pages();

    // set m_pages to m_pages_(technology before changing)
    m_printer_technology == ptFFF ? m_pages.swap(m_pages_fff) : m_pages.swap(m_pages_sla);

    // build Tab according to the technology, if it's not exist jet OR
    // set m_pages_(technology after changing) to m_pages
    // m_printer_technology will be set by Tab::load_current_preset()
    if (new_printer_technology == ptFFF)
    {
        if (m_pages_fff.empty())
        {
            build_fff();
            if (m_extruders_count > 1)
            {
                m_preset_bundle->update_multi_material_filament_presets();
                on_value_change("extruders_count", m_extruders_count);
            }
        }
        else
            m_pages.swap(m_pages_fff);

         wxGetApp().obj_list()->update_objects_list_filament_column(m_extruders_count);
    }
    else
        m_pages_sla.empty() ? build_sla() : m_pages.swap(m_pages_sla);

    rebuild_page_tree();
}

void TabPrinter::reload_config()
{
    refresh_nozzle_variant_ui(false);
    Tab::reload_config();

    // "extruders_count" doesn't update from the update_config(),
    // so update it implicitly
    if (m_active_page && m_active_page->title() == "Multimaterial")
        m_active_page->set_value("extruders_count", int(m_extruders_count));
}

void TabPrinter::activate_selected_page(std::function<void()> throw_if_canceled)
{
    // Map fields before a lazily-created Extruder page builds its controls.
    refresh_nozzle_variant_ui(false);
    Tab::activate_selected_page(throw_if_canceled);
    refresh_nozzle_variant_ui(false);

    // "extruders_count" doesn't update from the update_config(),
    // so update it implicitly
    if (m_active_page && m_active_page->title() == "Multimaterial")
        m_active_page->set_value("extruders_count", int(m_extruders_count));
}

void TabPrinter::clear_pages()
{
    Tab::clear_pages();
    m_reset_to_filament_color = nullptr;
    PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(this);
    state.extruders.clear();
    state.motion_groups.clear();
    state.updating = false;
}

void TabPrinter::toggle_options()
{
    if (!m_active_page || m_presets->get_edited_preset().printer_technology() == ptSLA)
        return;

    //BBS: whether the preset is Bambu Lab printer
    bool is_BBL_printer = false;
    bool is_CX_printer  = false;
    if (m_preset_bundle) {
       is_BBL_printer = wxGetApp().preset_bundle->is_bbl_vendor();
       is_CX_printer  = wxGetApp().preset_bundle->is_cx_vendor();
    }


    bool have_multiple_extruders = true;
    //m_extruders_count > 1;
    //if (m_active_page->title() == "Custom G-code") {
    //    toggle_option("change_filament_gcode", have_multiple_extruders);
    //}
    if (m_active_page->title() == L("Basic information")) {

        // SoftFever: hide BBL specific settings
        for (auto el :
             {"scan_first_layer", "machine_load_filament_time", "machine_unload_filament_time", "machine_tool_change_time", "bbl_calib_mark_logo", "bbl_use_printhost"})
          toggle_line(el, is_BBL_printer);

        for (auto el : {"machine_load_filament_time", "machine_unload_filament_time", "machine_tool_change_time"})
            toggle_line(el, is_CX_printer);

        // SoftFever: hide non-BBL settings
        for (auto el : {"use_firmware_retraction", "use_relative_e_distances", "support_multi_bed_types", "pellet_modded_printer"})
          toggle_line(el, !is_BBL_printer);
    }

    if (m_active_page->title() == L("Multimaterial")) {
        // SoftFever: hide specific settings for BBL printer
        for (auto el : {
                 "enable_filament_ramming",
                 "cooling_tube_retraction",
                 "cooling_tube_length",
                 "parking_pos_retraction",
                 "extra_loading_move",
                 "high_current_on_filament_swap",
             })
            toggle_option(el, !is_BBL_printer);
        auto bSEMM = m_config->opt_bool("single_extruder_multi_material");
        if (!bSEMM && m_config->opt_bool("manual_filament_change")) {
            DynamicPrintConfig new_conf = *m_config;
            new_conf.set_key_value("manual_filament_change", new ConfigOptionBool(false));
            load_config(new_conf);
        }
        toggle_option("extruders_count", !bSEMM);
        toggle_option("manual_filament_change", bSEMM);
    }
    wxString extruder_number;
    long val = 1;
    if ( m_active_page->title().IsSameAs(L("Extruder")) ||
        (m_active_page->title().StartsWith("Extruder ", &extruder_number) && extruder_number.ToLong(&val) &&
        val > 0 && (size_t)val <= m_extruders_count))
    {
        size_t i = size_t(val - 1);
        if (has_nozzle_type_parameters(*m_config) &&
            !printer_nozzle_variant_ui_state(this).configuration_error.empty())
            return;
        const auto& state = printer_nozzle_variant_ui_state(this);
        if (state.shared_page && state.parameter_type.selected < 0)
            return;
        const size_t variant_i = state.shared_page ? size_t(state.parameter_type.selected) :
            size_t(std::max(0, printer_nozzle_variant_config_index(*m_config, *m_preset_bundle, int(i))));
        const bool have_retract_length = (state.shared_page && is_nozzle_type_auto_field("retraction_length")) ||
            m_config->opt_float("retraction_length", variant_i) > 0;

        // when using firmware retraction, firmware decides retraction length
        bool use_firmware_retraction = m_config->opt_bool("use_firmware_retraction");
        toggle_option("retraction_length", !use_firmware_retraction, variant_i);

        // user can customize travel length if we have retraction length or we"re using
        // firmware retraction
        toggle_option("retraction_minimum_travel", have_retract_length || use_firmware_retraction, variant_i);

        // user can customize other retraction options if retraction is enabled
        //BBS
        bool retraction = have_retract_length || use_firmware_retraction;
        std::vector<std::string> vec = { "z_hop", "retract_when_changing_layer" };
        for (auto el : vec)
            toggle_option(el, retraction, variant_i);

        // retract lift above / below + enforce only applies if using retract lift
        vec.resize(0);
        vec = {"retract_lift_above", "retract_lift_below"};
        for (auto el : vec)
          toggle_option(el, retraction && (m_config->opt_float("z_hop", variant_i) > 0), variant_i);
        toggle_option("retract_lift_enforce",
                      retraction && (m_config->opt_float("z_hop", variant_i) > 0), variant_i);

        // some options only apply when not using firmware retraction
        vec.resize(0);
        vec = {"retraction_speed", "deretraction_speed",    "retract_before_wipe",
               "retract_restart_extra", "wipe",
               "wipe_distance"};
        for (auto el : vec)
            //BBS
            toggle_option(el, retraction && !use_firmware_retraction, variant_i);

        bool wipe = retraction && m_config->opt_bool("wipe", variant_i);
        toggle_option("retract_before_wipe", wipe, variant_i);
        if (use_firmware_retraction && wipe) {
            //wxMessageDialog dialog(parent(),
            MessageDialog dialog(parent(),
                _(L("The Wipe option is not available when using the Firmware Retraction mode.\n"
                    "\nShall I disable it in order to enable Firmware Retraction?")),
                _(L("Firmware Retraction")), wxICON_WARNING | wxYES | wxNO);

            DynamicPrintConfig new_conf = *m_config;
            if (dialog.ShowModal() == wxID_YES) {
                auto wipe = static_cast<ConfigOptionBools*>(m_config->option("wipe")->clone());
                for (size_t w = 0; w < wipe->values.size(); w++)
                    wipe->values[w] = false;
                new_conf.set_key_value("wipe", wipe);
            }
            else {
                auto* opt = static_cast<ConfigOptionBool*>(m_config->option("use_firmware_retraction")->clone());
                opt->value = false;
                new_conf.set_key_value("use_firmware_retraction", opt);
            }
            CallAfter([=]() {
                load_config(new_conf);
             });
            
           
            
            
        }
        // BBS
        toggle_option("wipe_distance", wipe, variant_i);

        toggle_option("retract_length_toolchange", have_multiple_extruders, variant_i);

        bool toolchange_retraction = m_config->opt_float("retract_length_toolchange", variant_i) > 0;
        toggle_option("retract_restart_extra_toolchange", have_multiple_extruders && toolchange_retraction, variant_i);
        const DynamicPrintConfig& print_config = m_preset_bundle->prints.get_edited_preset().config;
        const bool prime_tower_enabled = config_has_enabled_prime_tower(print_config);
        toggle_option("no_prime_tower_retract_restart_extra",
                      have_multiple_extruders && toolchange_retraction && !prime_tower_enabled);

        toggle_option("long_retractions_when_cut", !use_firmware_retraction && m_config->opt_int("enable_long_retraction_when_cut"), variant_i);
        toggle_line("retraction_distances_when_cut#" + std::to_string(i),
                    m_config->opt_bool("long_retractions_when_cut", variant_i));
        //toggle_option("retraction_distances_when_cut", m_config->opt_bool("long_retractions_when_cut",i),i);
        
        toggle_option("travel_slope", m_config->opt_enum("z_hop_types", variant_i) != ZHopType::zhtNormal, variant_i);
    }

    if (m_active_page->title() == L("Motion ability")) {
        auto gcf = m_config->option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")->value;
        bool silent_mode = m_config->opt_bool("silent_mode");
        int  max_field   = silent_mode ? 2 : 1;
        for (int i = 0; i < max_field; ++i)
            toggle_option("machine_max_acceleration_travel", gcf != gcfMarlinLegacy && gcf != gcfKlipper, i);
        toggle_line("machine_max_acceleration_travel", gcf != gcfMarlinLegacy && gcf != gcfKlipper);
    }


    toggleByUserMode();
}

void TabPrinter::update()
{
    m_update_cnt++;
    m_presets->get_edited_preset().printer_technology() == ptFFF ? update_fff() : update_sla();
    m_update_cnt--;

    update_description_lines();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    if (m_update_cnt == 0 && wxGetApp().mainframe)
        wxGetApp().mainframe->on_config_changed(m_config);
}

void TabPrinter::update_fff()
{
    if (m_use_silent_mode != m_config->opt_bool("silent_mode"))	{
        m_rebuild_kinematics_page = true;
        m_use_silent_mode = m_config->opt_bool("silent_mode");
    }

    toggle_options();

    // The printer dialog and the process sidebar own different pages.
    // An edit, reset or preset switch must also lay out the open process page.
    // Inactive pages apply the same rule when they are activated.
    if (Tab* process = wxGetApp().get_tab(Preset::TYPE_PRINT)) {
        if (Line* row = process->get_line("single_color_time_flush_tower")) {
            const bool visible = show_single_color_time_flush_tower(*m_config);
            if (row->toggle_visible != visible) {
                row->toggle_visible = visible;
                process->update_visibility();
            }
        }
    }
}

void TabPrinter::update_sla()
{ ; }

void Tab::update_ui_items_related_on_parent_preset(const Preset* selected_preset_parent)
{
    m_is_default_preset = selected_preset_parent != nullptr && selected_preset_parent->is_default;

    m_bmp_non_system = selected_preset_parent ? &m_bmp_value_unlock : &m_bmp_white_bullet;
    m_ttg_non_system = selected_preset_parent ? &m_ttg_value_unlock : &m_ttg_white_bullet_ns;
    m_tt_non_system  = selected_preset_parent ? &m_tt_value_unlock  : &m_ttg_white_bullet_ns;
}

//BBS: reactive the preset combo box
void Tab::reactive_preset_combo_box()
{
    if (!m_presets_choice) return;
    //BBS: add workaround to fix the issue caused by wxwidget 3.15 upgrading
    m_presets_choice->Enable(false);
    m_presets_choice->Enable(true);
}

// Initialize the UI from the current preset
void Tab::load_current_preset(Preset::Type trigger/* = Preset::Type::TYPE_INVALID*/)
{
    // Page::activate reloads cached fields and their nozzle layout on demand.
    // Changing just the process must not destroy and prebuild all six pages.
    if (trigger == Preset::TYPE_PRINTER)
        discard_inactive_process_pages(*this, m_pages, m_active_page);
    // A linked printer edit also reloads its dependent process tab. Keep the
    // backup across that refresh, but never across a preset change or an
    // explicit reload (including project loading and undo/redo).
    if (trigger == Preset::TYPE_INVALID || m_no_wipe_process_name != m_presets->get_selected_preset().name ||
        m_no_wipe_printer_name != m_preset_bundle->printers.get_selected_preset().name) {
        m_no_wipe_printer_backup.clear();
    }
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": enter");
    // Filament presets may still use the legacy single-row representation.
    // Normalize the selected and edited configs before update()/reload_config()
    // so opening the dialog does not create a false dirty state.
    update_filament_nozzle_variant_switch(false);
    const Preset& preset = m_presets->get_edited_preset();

    update_btns_enabling();

    update();
    if (m_type == Slic3r::Preset::TYPE_PRINTER) {
        // For the printer profile, generate the extruder pages.
        if (preset.printer_technology() == ptFFF)
        {
            on_preset_loaded();
            wxGetApp().obj_list()->update_plate_values_for_items();
            wxGetApp().plater()->get_view3D_canvas3D()->deselect_all();
        }
        else
            wxGetApp().obj_list()->update_objects_list_filament_column(1);
    } else if (m_type == Slic3r::Preset::TYPE_PRINT && trigger == Slic3r::Preset::TYPE_PRINTER) {
        if (preset.name == "Default Setting") {
            auto        presets = m_presets->get_presets();
            for (auto idx = 0; idx < presets.size(); idx++) {
                if (presets[idx].is_project_embedded) {
                    m_presets->set_idx_selected(idx);
                    m_presets->get_edited_preset() = presets[idx];
                }
            }
        } else if (preset.is_project_embedded &&
                   !(has_nozzle_type_parameters(preset.config) &&
                     has_nozzle_type_parameters(m_preset_bundle->printers.get_edited_preset().config))) {
            // Type-based sources were already resolved for this printer. Keep a
            // restored embedded process instead of replacing it with a system default.
            auto presets = m_presets->get_presets();
            std::string printerName = wxGetApp().preset_bundle->printers.get_selected_preset_name();
            Preset* preset = wxGetApp().preset_bundle->printers.find_preset(printerName);
            std::string processName = "";
            if (preset != nullptr) {
                ConfigOptionString* opt = preset->config.opt<ConfigOptionString>("default_print_profile");
                if (opt != nullptr && opt->value != "Default Setting") {
                    processName = opt->value;
                }
            }
            int firstSystemIdx = -1;
            int processIdx = -1;
            int projectIdx = -1;
            for (auto idx = 0; idx < presets.size(); idx++) {
                if (presets[idx].is_visible && presets[idx].is_compatible) {
                    if (presets[idx].is_system) {
                        if (firstSystemIdx == -1) {
                            firstSystemIdx = idx;
                        }
                        if (!processName.empty() && processIdx == -1 && processName == presets[idx].name) {
                            processIdx = idx;
                        }
                    } else if (presets[idx].is_project_embedded) {
                        if (projectIdx == -1) {
                            projectIdx = idx;
                        }
                    }
                }
            }
            if (processIdx != -1) {
                Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
                if (tab != nullptr) {
                    if (tab->m_nPrintUnsavedChanges == 0 || tab->m_nPrintUnsavedChanges == -1) {
                        m_presets->set_idx_selected(processIdx);
                        m_presets->get_edited_preset() = presets[processIdx];
                    } else if (tab->m_nPrintUnsavedChanges == 2) {
                        wxGetApp().preset_bundle->prints.get_selected_preset().set_dirty(false);
                        m_presets->set_idx_selected(processIdx);
                        std::vector<std::string> dirty_options = presets[processIdx].config.diff(m_presets->get_edited_preset().config);
                        if (dirty_options.size() > 0) {
                            wxGetApp().preset_bundle->prints.get_selected_preset().set_dirty();
                        }
                    }
                }
            } else if (firstSystemIdx != -1) {
                m_presets->set_idx_selected(firstSystemIdx);
                m_presets->get_edited_preset() = presets[firstSystemIdx];
            } /* else if (projectIdx != -1) {
                Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
                if (tab != nullptr) {
                    if (tab->m_nPrintUnsavedChanges == 0) {
                        m_presets->set_idx_selected(projectIdx);
                        m_presets->get_edited_preset() = presets[projectIdx];
                    } else if (tab->m_nPrintUnsavedChanges == 2) {
                        wxGetApp().preset_bundle->prints.get_selected_preset().set_dirty(false);
                        m_presets->set_idx_selected(projectIdx);
                        std::vector<std::string> dirty_options = presets[projectIdx].config.diff(m_presets->get_edited_preset().config);
                        if (dirty_options.size() > 0) {
                            wxGetApp().preset_bundle->prints.get_selected_preset().set_dirty();
                        }
                    }
                }
            }*/
        }
    }

    // Materialize and select the current process nozzle-variant row before
    // reloading fields.
    update_process_extruder_switch(false);

    // Reload preset pages with the new configuration values.
    reload_config();
    update_support_options_visibility();

    update_ui_items_related_on_parent_preset(m_presets->get_selected_preset_parent());

//	m_undo_to_sys_btn->Enable(!preset.is_default);

#if 0
    // use CallAfter because some field triggers schedule on_change calls using CallAfter,
    // and we don't want them to be called after this update_dirty() as they would mark the
    // preset dirty again
    // (not sure this is true anymore now that update_dirty is idempotent)
    wxTheApp->CallAfter([this]
#endif
    {
        // checking out if this Tab exists till this moment
        if (!wxGetApp().checked_tab(this))
            return;
        // Sidebar::update_presets refreshes this same combo below. Rebuilding
        // it twice also briefly clears the displayed selection on Windows.
        if (!is_sidebar_process_preset(*this, m_type) || this != wxGetApp().get_tab(Preset::TYPE_PRINT))
            update_tab_ui();

        // update show/hide tabs
        if (m_type == Slic3r::Preset::TYPE_PRINTER) {
            const PrinterTechnology printer_technology = m_presets->get_edited_preset().printer_technology();
            if (printer_technology != static_cast<TabPrinter*>(this)->m_printer_technology)
            {
                // The change of the technology requires to remove some of unrelated Tabs
                // During this action, wxNoteBook::RemovePage invoke wxEVT_NOTEBOOK_PAGE_CHANGED
                // and as a result a function select_active_page() is called fron Tab::OnActive()
                // But we don't need it. So, to avoid activation of the page, set m_active_page to NULL
                // till unusable Tabs will be deleted
                Page* tmp_page = m_active_page;
                m_active_page = nullptr;
                for (auto tab : wxGetApp().tabs_list) {
                    if (tab->type() == Preset::TYPE_PRINTER) { // Printer tab is shown every time
                        int cur_selection = wxGetApp().tab_panel()->GetSelection();
                        if (cur_selection != 0)
                            wxGetApp().tab_panel()->SetSelection(wxGetApp().tab_panel()->GetPageCount() - 1);
                        continue;
                    }
                    if (tab->supports_printer_technology(printer_technology))
                    {
#ifdef _MSW_DARK_MODE
                        if (!wxGetApp().tabs_as_menu()) {
                            std::string bmp_name = tab->type() == Slic3r::Preset::TYPE_FILAMENT      ? "spool" :
                                                   tab->type() == Slic3r::Preset::TYPE_SLA_MATERIAL  ? "" : "cog";
                            tab->Hide(); // #ys_WORKAROUND : Hide tab before inserting to avoid unwanted rendering of the tab
                            dynamic_cast<Notebook*>(wxGetApp().tab_panel())->InsertPage(wxGetApp().tab_panel()->FindPage(this), tab, tab->title(), bmp_name);
                        }
                        else
#endif
                            wxGetApp().tab_panel()->InsertPage(wxGetApp().tab_panel()->FindPage(this), tab, tab->title(), "");
                        #ifdef __linux__ // the tabs apparently need to be explicitly shown on Linux (pull request #1563)
                            int page_id = wxGetApp().tab_panel()->FindPage(tab);
                            wxGetApp().tab_panel()->GetPage(page_id)->Show(true);
                        #endif // __linux__
                    }
                    else {
                        int page_id = wxGetApp().tab_panel()->FindPage(tab);
                        wxGetApp().tab_panel()->GetPage(page_id)->Show(false);
                        wxGetApp().tab_panel()->RemovePage(page_id);
                    }
                }
                static_cast<TabPrinter*>(this)->m_printer_technology = printer_technology;
                m_active_page = tmp_page;
#ifdef _MSW_DARK_MODE
                if (!wxGetApp().tabs_as_menu())
                    dynamic_cast<Notebook*>(wxGetApp().tab_panel())->SetPageImage(wxGetApp().tab_panel()->FindPage(this), printer_technology == ptFFF ? "printer" : "sla_printer");
#endif
            }
            on_presets_changed();
            if (printer_technology == ptFFF) {
                static_cast<TabPrinter*>(this)->m_initial_extruders_count = static_cast<const ConfigOptionFloats*>(m_presets->get_selected_preset().config.option("nozzle_diameter"))->values.size(); //static_cast<TabPrinter*>(this)->m_extruders_count;
                const Preset* parent_preset = m_presets->get_selected_preset_parent();
                static_cast<TabPrinter*>(this)->m_sys_extruders_count = parent_preset == nullptr ? 0 :
                    static_cast<const ConfigOptionFloats*>(parent_preset->config.option("nozzle_diameter"))->values.size();
            }
        }
        else {
            on_presets_changed();
            if (m_type == Preset::TYPE_SLA_PRINT || m_type == Preset::TYPE_PRINT)
                update_frequently_changed_parameters();
        }
        m_opt_status_value = (m_presets->get_selected_preset_parent() ? osSystemValue : 0) | osInitValue;
        init_options_list();
        update_visibility();
        update_changed_ui();
    }
#if 0
    );
#endif
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": exit");
}

//Regerenerate content of the page tree.
void Tab::rebuild_page_tree()
{
    if (m_page_tree_rebuild_deferred)
        return;

    // get label of the currently selected item
    auto sel_item = m_tabctrl->GetSelection();
    // BBS: fix new layout, record last select
    if (sel_item < 0)
        sel_item = m_last_select_item;
    const auto selected = sel_item >= 0 ? m_tabctrl->GetItemText(sel_item) : "";

    // The preset editor's horizontal buttons live outside the frozen Tab. Recreating
    // them on every preset switch exposes their default size before the first layout.
    const bool preset_editor = dynamic_cast<ParamsDialog*>(m_parent->GetParent()) != nullptr;
    const bool reuse_buttons = preset_editor && m_tabctrl->GetCount() ==
        std::count_if(m_pages.begin(), m_pages.end(), [](const auto& page) { return page->get_show(); });

    m_disable_tree_sel_changed_event = true;
    if (!reuse_buttons)
        m_tabctrl->DeleteAllItems();

    int item = -1;
    int index = 0;
    bool same_page = false;
    for (const auto& p : m_pages) {
        if (!p->get_show())
            continue;
        const auto title = translate_category(p->title(), m_type);
        if (!reuse_buttons)
            m_tabctrl->AppendItem(title, p->iconID());
        else if (m_tabctrl->GetItemText(index) != title)
            m_tabctrl->SetItemText(index, title);
        m_tabctrl->SetItemTextColour(index, p->get_item_colour() == m_modified_label_clr ? &m_modified_label_clr : nullptr);
        if (title == selected) {
            item = index;
            same_page = p.get() == m_active_page;
        }
        ++index;
    }
    if (preset_editor) {
        m_tabctrl->GetParent()->Layout();
        m_tabctrl->Layout();
    }
    // A replacement page can have the same title and still need activation.
    if (!same_page || !m_parent->is_active_and_shown_tab(this))
        m_tabctrl->Unselect();
    // BBS: not select on hide tab
    if (item == -1 && m_parent->is_active_and_shown_tab(this)) {
        // this is triggered on first load, so we don't disable the sel change event
        item = m_tabctrl->GetFirstVisibleItem();
    }
    // BBS: fix new layout, record last select
    if (sel_item == m_last_select_item)
        m_last_select_item = item;
    else
        m_last_select_item = NULL;

    // allow activate page before selection of a page_tree item
    m_disable_tree_sel_changed_event = false;
    //BBS: GUI refactor
    if (item >= 0)
    {
        bool ret = update_current_page_in_background(item);
        //if m_active_page is changed in update_current_page_in_background
        //will just update the selected item of the treectrl
         if (m_parent->is_active_and_shown_tab(this)) // FIX: modify state not update
            m_tabctrl->SelectItem(item);
    }

    // update_changed_tree_ui() works out which pages hold modified values, but does nothing while the tree has
    // no items, and the tree may only be built when the tab is first shown (see request_page_tree_rebuild()).
    // Work the colours out again now that the items exist, or a page changed before that is not marked.
    update_changed_tree_ui();
}

void Tab::request_page_tree_rebuild()
{
    if (m_parent->get_current_tab() != this) {
        defer_page_tree_rebuild();
        return;
    }
    m_page_tree_rebuild_deferred = false;
    rebuild_page_tree();
}

void Tab::ensure_page_tree_rebuilt()
{
    if (!m_page_tree_rebuild_deferred)
        return;
    m_page_tree_rebuild_deferred = false;
    rebuild_page_tree();
}

void Tab::update_btns_enabling()
{
    const Preset& preset = m_presets->get_edited_preset();
    const bool can_delete = m_type == Preset::TYPE_PRINT && !preset.is_default && !preset.is_system;
    m_btn_delete_preset->Show(can_delete);

    //if (m_btn_edit_ph_printer)
    //    m_btn_edit_ph_printer->SetToolTip( m_preset_bundle->physical_printers.has_selection() ?
    //                                       _L("Edit physical printer") : _L("Add physical printer"));
}

void Tab::update_preset_choice()
{
    if (m_presets_choice)
        m_presets_choice->update();
    update_btns_enabling();
}

bool Tab::isCurrent_reset_system()
{
    const Preset& preset = m_presets->get_edited_preset();
    bool res = (m_type == Preset::TYPE_PRINTER && m_preset_bundle->physical_printers.has_selection())
        || (!preset.is_default && !preset.is_system);
    return res;
}
// Called by the UI combo box when the user switches profiles, and also to delete the current profile.
// Select a preset by a name.If !defined(name), then the default preset is selected.
// If the current profile is modified, user is asked to save the changes.
bool Tab::select_preset(std::string preset_name, bool delete_current /*=false*/, const std::string& last_selected_ph_printer_name/* =""*/,
                        bool force_select, bool* user_canceled)
{
    if (user_canceled)
        *user_canceled = false;
    ParameterSwitchTrace trace("Tab.select_preset", this);
    trace.note("SELECTION", " type=", int(m_type), " requested=", preset_name, " delete=", delete_current, " force=", force_select);
    if (ParameterSwitchTrace::enabled() && m_presets != nullptr)
        trace.note("PREVIOUS", " selected=", m_presets->get_selected_preset().name, " edited=", m_presets->get_edited_preset().name);
    m_nPrintUnsavedChanges = -1;
    BOOST_LOG_TRIVIAL(info) << boost::format("select preset, name %1%, delete_current %2%")
        %preset_name %delete_current;
    if (preset_name.empty()) {
        if (delete_current) {
            // Find an alternate preset to be selected after the current preset is deleted.
            const std::deque<Preset> &presets 		= m_presets->get_presets();
            size_t    				  idx_current   = m_presets->get_idx_selected();
            // Find the next visible preset.
            size_t 				      idx_new       = idx_current + 1;
            if (idx_new < presets.size())
                for (; idx_new < presets.size() && ! presets[idx_new].is_visible; ++ idx_new) ;
            if (idx_new == presets.size())
                for (idx_new = idx_current - 1; idx_new > 0 && ! presets[idx_new].is_visible; -- idx_new);
            preset_name = presets[idx_new].name;
            BOOST_LOG_TRIVIAL(info) << boost::format("cause by delete current ,choose the next visible, idx %1%, name %2%")
                                        %idx_new %preset_name;
        } else {
            //BBS select first visible item first
            const std::deque<Preset> &presets 		= this->m_presets->get_presets();
            size_t 				      idx_new = 0;
            if (idx_new < presets.size())
                for (; idx_new < presets.size() && ! presets[idx_new].is_visible; ++ idx_new) ;
            preset_name = presets[idx_new].name;
            if (idx_new == presets.size()) {
                // If no name is provided, select the "-- default --" preset.
                preset_name = m_presets->default_preset().name;
            }
            BOOST_LOG_TRIVIAL(info) << boost::format("not cause by delete current ,choose the first visible, idx %1%, name %2%")
                                        %idx_new %preset_name;
        }
    }
    //BBS: add project embedded preset logic and refine is_external
    assert(! delete_current || (m_presets->get_edited_preset().name != preset_name && (m_presets->get_edited_preset().is_user() || m_presets->get_edited_preset().is_project_embedded)));
    //assert(! delete_current || (m_presets->get_edited_preset().name != preset_name && m_presets->get_edited_preset().is_user()));
    bool current_dirty = ! delete_current && m_presets->current_is_dirty();
    bool print_tab     = m_presets->type() == Preset::TYPE_PRINT || m_presets->type() == Preset::TYPE_SLA_PRINT;
    bool printer_tab   = m_presets->type() == Preset::TYPE_PRINTER;
    const auto previous_printer = printer_tab ? m_preset_bundle->printer_selection() : PresetBundle::PrinterSelection{};
    // These snapshots belong to this selection only, including cancellation and failed selection.
    std::map<Preset::Type, PrinterSwitchEdits> switch_edits;
    if (printer_tab && !preset_name.empty() && !m_presets->find_preset(preset_name, false, true)) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": printer preset not found: " << preset_name;
        return false;
    }
    const bool previous_in_plate_toolchange = printer_tab && current_printer_in_plate_toolchange();
    bool canceled      = false;
    bool dialog_canceled = false;
    bool no_transfer = false;
    bool technology_changed = false;
    m_dependent_tabs.clear();
    // A named printer preset has its own hardware and remembered project state,
    // even within the same model. Only the diameter/mode controls preserve the
    // current hardware through Plater::set_nozzle_diameter_mode().
    if ((m_presets->type() == Preset::TYPE_FILAMENT) && !preset_name.empty())
    {
        Preset *to_be_selected = m_presets->find_preset(preset_name, false, true);
        if (to_be_selected) {
            std::string current_type, to_select_type;
            ConfigOptionStrings* cur_opt = dynamic_cast <ConfigOptionStrings *>(m_presets->get_edited_preset().config.option("filament_type"));
            ConfigOptionStrings* to_select_opt = dynamic_cast <ConfigOptionStrings *>(to_be_selected->config.option("filament_type"));
            if (cur_opt && (cur_opt->values.size() > 0)) {
                current_type =  cur_opt->values[0];
            }
            if (to_select_opt && (to_select_opt->values.size() > 0)) {
                to_select_type =  to_select_opt->values[0];
            }
            if (current_type != to_select_type)
                no_transfer = true;
        }
    }
    else if (printer_tab)
        no_transfer = true;
#if AUTO_CONVERT_3MF
    if (current_dirty && false) {
        canceled = true;
        BOOST_LOG_TRIVIAL(info) << boost::format("current dirty and cancelled");
    }
#else
    if (current_dirty && !may_discard_current_dirty_preset(nullptr, preset_name, no_transfer, nullptr, &dialog_canceled) && !force_select) {
        canceled = true;
        BOOST_LOG_TRIVIAL(info) << boost::format("current dirty and cancelled");
    }
#endif

    else if (print_tab) {
        // Before switching the print profile to a new one, verify, whether the currently active filament or SLA material
        // are compatible with the new print.
        // If it is not compatible and the current filament or SLA material are dirty, let user decide
        // whether to discard the changes or keep the current print selection.
        PresetWithVendorProfile printer_profile = m_preset_bundle->printers.get_edited_preset_with_vendor_profile();
        PrinterTechnology  printer_technology = printer_profile.preset.printer_technology();
        PresetCollection  &dependent = (printer_technology == ptFFF) ? m_preset_bundle->filaments : m_preset_bundle->sla_materials;
        bool 			   old_preset_dirty = dependent.current_is_dirty();
        bool 			   new_preset_compatible = is_compatible_with_print(dependent.get_edited_preset_with_vendor_profile(),
        	m_presets->get_preset_with_vendor_profile(*m_presets->find_preset(preset_name, true)), printer_profile);
        if (! canceled)
            canceled = old_preset_dirty &&
                !may_discard_current_dirty_preset(&dependent, preset_name, false, nullptr, &dialog_canceled) &&
                !new_preset_compatible && !force_select;
        if (! canceled) {
            // The preset will be switched to a different, compatible preset, or the '-- default --'.
            m_dependent_tabs.emplace_back((printer_technology == ptFFF) ? Preset::Type::TYPE_FILAMENT : Preset::Type::TYPE_SLA_MATERIAL);
            if (old_preset_dirty && ! new_preset_compatible)
                dependent.discard_current_changes();
        }
        BOOST_LOG_TRIVIAL(info) << boost::format("select process, new_preset_compatible %1%, old_preset_dirty %2%, cancelled %3%")
            %new_preset_compatible %old_preset_dirty % canceled;
    } else if (printer_tab) {
        // Before switching the printer to a new one, verify, whether the currently active print and filament
        // are compatible with the new printer.
        // If they are not compatible and the current print or filament are dirty, let user decide
        // whether to discard the changes or keep the current printer selection.
        //
        // With the introduction of the SLA printer types, we need to support switching between
        // the FFF and SLA printers.
        const Preset 		&new_printer_preset     = *m_presets->find_preset(preset_name, true);
		const PresetWithVendorProfile new_printer_preset_with_vendor_profile = m_presets->get_preset_with_vendor_profile(new_printer_preset);
        PrinterTechnology    old_printer_technology = m_presets->get_edited_preset().printer_technology();
        PrinterTechnology    new_printer_technology = new_printer_preset.printer_technology();
        if (new_printer_technology == ptSLA && old_printer_technology == ptFFF && !wxGetApp().may_switch_to_SLA_preset(_omitL("New printer preset selected")))
            canceled = true;
        else {
            struct PresetUpdate {
                Preset::Type         tab_type;
                PresetCollection 	*presets;
                PrinterTechnology    technology;
                bool    	         old_preset_dirty;
                bool         	     new_preset_compatible;
            };
            std::vector<PresetUpdate> updates = {
                { Preset::Type::TYPE_PRINT,         &m_preset_bundle->prints,       ptFFF },
                //{ Preset::Type::TYPE_SLA_PRINT,     &m_preset_bundle->sla_prints,   ptSLA },
                { Preset::Type::TYPE_FILAMENT,      &m_preset_bundle->filaments,    ptFFF },
                //{ Preset::Type::TYPE_SLA_MATERIAL,  &m_preset_bundle->sla_materials,ptSLA }
            };
            const bool transfer_by_type = old_printer_technology == ptFFF && new_printer_technology == ptFFF &&
                (previous_printer.type_parameters || has_nozzle_type_parameters(new_printer_preset.config));
            for (PresetUpdate &pu : updates) {
                pu.old_preset_dirty = (old_printer_technology == pu.technology) && pu.presets->current_is_dirty();
                pu.new_preset_compatible = (new_printer_technology == pu.technology) && is_compatible_with_printer(pu.presets->get_edited_preset_with_vendor_profile(), new_printer_preset_with_vendor_profile);
                if (!canceled && pu.old_preset_dirty && !force_select) {
                    std::vector<std::string> options;
                    auto *selected = transfer_by_type ? &options : nullptr;
#if AUTO_CONVERT_3MF
                    canceled = !may_transfer_current_dirty_preset(pu.presets, preset_name, false, selected);
#else
                    canceled = !may_discard_current_dirty_preset(pu.presets, preset_name, false, selected, &dialog_canceled);
#endif
                    if (!canceled && !options.empty()) {
                        try {
                            switch_edits.emplace(pu.tab_type, m_preset_bundle->capture_printer_switch_edits(pu.tab_type, std::move(options)));
                        } catch (const ConfigurationError &error) {
                            canceled = true;
                            MessageDialog dialog(m_parent, wxString::FromUTF8(error.what()), _L("Error"), wxOK | wxICON_ERROR);
                            dialog.ShowModal();
                        }
                    }
                }
            }
            if (!canceled) {
                for (PresetUpdate &pu : updates) {
                    // The preset will be switched to a different, compatible preset, or the '-- default --'.
                    if (pu.technology == new_printer_technology)
                        m_dependent_tabs.emplace_back(pu.tab_type);
                    if (pu.old_preset_dirty && !pu.new_preset_compatible)
                        pu.presets->discard_current_changes();
                    // Cache the accepted save/discard result, not an older mode's edits.
                    // Otherwise switching back could resurrect discarded process/material values.
                    m_preset_bundle->cache_nozzle_type_preset_edits(pu.tab_type);
                }
            }
        }
        if (! canceled)
        	technology_changed = old_printer_technology != new_printer_technology;

        BOOST_LOG_TRIVIAL(info) << boost::format("select machine, technology_changed %1%, canceled %2%")
                %technology_changed  % canceled;
    }

    BOOST_LOG_TRIVIAL(info) << boost::format("before delete action, canceled %1%, delete_current %2%") %canceled %delete_current;
    bool        delete_third_printer = false;
    std::deque<Preset> filament_presets;
    std::deque<Preset> process_presets;
    if (! canceled && delete_current) {
        // Delete the file and select some other reasonable preset.
        // It does not matter which preset will be made active as the preset will be re-selected from the preset_name variable.
        // The 'external' presets will only be removed from the preset list, their files will not be deleted.
        try {
            //BBS delete preset
            Preset &current_preset = m_presets->get_selected_preset();
            
            // Obtain compatible filament and process presets for printers
            if (m_preset_bundle && m_presets->get_preset_base(current_preset) == &current_preset && printer_tab && !current_preset.is_system) {
                delete_third_printer = true;
                for (const Preset &preset : m_preset_bundle->filaments.get_presets()) {
                    if (preset.is_compatible && !preset.is_default) {
                        if (preset.inherits() != "") 
                            filament_presets.push_front(preset);
                        else
                            filament_presets.push_back(preset);
                        if (!preset.setting_id.empty()) { m_preset_bundle->filaments.set_sync_info_and_save(preset.name, preset.setting_id, "delete", 0); }
                    }
                }
                for (const Preset &preset : m_preset_bundle->prints.get_presets()) {
                    if (preset.is_compatible && !preset.is_default) {
                        if (preset.inherits() != "")
                            process_presets.push_front(preset);
                        else
                            process_presets.push_back(preset);
                        if (!preset.setting_id.empty()) { m_preset_bundle->filaments.set_sync_info_and_save(preset.name, preset.setting_id, "delete", 0); }
                    }
                }
            }
            if (!current_preset.setting_id.empty()) {
                m_presets->set_sync_info_and_save(current_preset.name, current_preset.setting_id, "delete", 0);
                wxGetApp().delete_preset_from_cloud(current_preset.setting_id);
            }
            BOOST_LOG_TRIVIAL(info) << "delete preset = " << current_preset.name << ", setting_id = " << current_preset.setting_id;
            BOOST_LOG_TRIVIAL(info) << boost::format("will delete current preset...");
            const std::string deleted_preset_name = current_preset.name;
            if (m_presets->delete_current_preset())
                m_preset_bundle->forget_nozzle_type_preset_edits(m_type, deleted_preset_name);
            else
                canceled = true;
        } catch (const std::exception & ex) {
            //FIXME add some error reporting!
            canceled = true;
            BOOST_LOG_TRIVIAL(info) << boost::format("found exception when delete: %1%") %ex.what();
        }
    }

    if (canceled) {
        // A later canceled dialog must not leave an earlier transfer cached.
        auto clear_transfer = [](Tab* tab) {
            tab->m_cache_config.clear();
            tab->m_cached_type_parameter_layout.reset();
            shared_nozzle_transfer_states().erase(tab);
        };
        clear_transfer(this);
        if (printer_tab)
            for (auto type : {Preset::TYPE_PRINT, Preset::TYPE_FILAMENT})
                if (auto* tab = wxGetApp().get_tab(type))
                    clear_transfer(tab);
        BOOST_LOG_TRIVIAL(info) << boost::format("canceled delete, update ui...");
        if (m_type == Preset::TYPE_PRINTER) {
            if (!last_selected_ph_printer_name.empty() &&
                m_presets->get_edited_preset().name == PhysicalPrinter::get_preset_name(last_selected_ph_printer_name)) {
                // If preset selection was canceled and previously was selected physical printer, we should select it back
                m_preset_bundle->physical_printers.select_printer(last_selected_ph_printer_name);
            }
            if (m_preset_bundle->physical_printers.has_selection()) {
                // If preset selection was canceled and physical printer was selected
                // we must disable selection marker for the physical printers
                m_preset_bundle->physical_printers.unselect_printer();
            }
        }

        update_tab_ui();

        // Trigger the on_presets_changed event so that we also restore the previous value in the plater selector,
        // if this action was initiated from the plater.
        on_presets_changed();
    } else {
        BOOST_LOG_TRIVIAL(info) << boost::format("successfully delete, will update compatibility");
        if (current_dirty)
            m_presets->discard_current_changes();

        // The unsaved-changes decision has already been applied. Cache that result
        // before switching, then restore the target recipe's project edits.
        // Generic collection selection also serves project import, where capturing
        // the previous project's editor would be incorrect.
        if (!delete_current)
            m_preset_bundle->cache_nozzle_type_preset_edits(m_type);
        if (printer_tab && !delete_current) {
            // Save the accepted source state before selecting the target. Save As
            // may have changed its name while resolving the unsaved edits.
            m_preset_bundle->cache_nozzle_printer_switch_state();
            m_preset_bundle->export_selections(*wxGetApp().app_config);
        }
        const bool is_selected = m_presets->select_preset_by_name(preset_name, false) || delete_current;
        if (is_selected)
            m_preset_bundle->restore_nozzle_type_preset_edits(m_type);
        assert(m_presets->get_edited_preset().name == preset_name || ! is_selected);
        if (is_selected && print_tab && !delete_current)
            m_preset_bundle->remember_single_nozzle_process(*wxGetApp().app_config);
        const auto target_printer = printer_tab ? m_preset_bundle->printer_selection() : PresetBundle::PrinterSelection{};
        const bool printer_model_changed = previous_printer.model != target_printer.model;
        const bool parameter_format_changed = previous_printer.type_parameters != target_printer.type_parameters;
        const bool reset_nozzle_state = is_selected && printer_tab && previous_printer.requires_nozzle_reset(target_printer);
        const bool remember_printer_config = printer_tab && wxGetApp().app_config->get_bool("remember_printer_config");
        // A palette prepared before adding the first model must survive a nozzle change too.
        const bool diameter_changed = !previous_printer.diameter.empty() && !target_printer.diameter.empty() &&
            previous_printer.diameter != target_printer.diameter;
        const bool project_uses_slots = printer_tab &&
            (m_preset_bundle->mixed_filaments.public_virtual_span() != 0 ||
             (wxGetApp().plater() != nullptr && !wxGetApp().plater()->model().objects.empty()));
        const bool keep_project_slots = is_selected && printer_tab &&
            previous_printer.technology == ptFFF && target_printer.technology == ptFFF &&
            !m_preset_bundle->filament_presets.empty() &&
            (printer_model_changed || ((diameter_changed || project_uses_slots) &&
                                       previous_printer.preset_name != target_printer.preset_name));
        const bool restore_printer_selections = remember_printer_config && !keep_project_slots;
        bool restored_nozzle_state = false;
        if (reset_nozzle_state) {
            m_preset_bundle->reset_project_nozzle_state_for_printer_switch();
            // The old editor slot belongs to the source machine. A dependent
            // tab refresh must not write the restored recipe into that slot.
            wxGetApp().plater()->sidebar().finish_param_edit();
        }
        if (is_selected && printer_tab)
            wxGetApp().ensure_active_printer_filaments();
        // Mark the print & filament enabled if they are compatible with the currently selected preset.
        // The following method should not discard changes of current print or filament presets on change of a printer profile,
        // if they are compatible with the current printer.
        // Showing incompatible presets must not retain a source from the old format.
        auto update_compatible_type = [delete_current, parameter_format_changed](bool technology_changed, bool on_page, bool show_incompatible_presets) {
            return (delete_current || technology_changed || parameter_format_changed) ? PresetSelectCompatibleType::Always :
                   on_page ? PresetSelectCompatibleType::Never :
                   show_incompatible_presets ? PresetSelectCompatibleType::OnlyIfWasCompatible : PresetSelectCompatibleType::Always;
        };
        if (current_dirty || delete_current || print_tab || printer_tab)
        {
            // The target still carries the source's process/material selections.
            // Do not overwrite its remembered choices with that intermediate state.
            if (!printer_tab)
                wxGetApp().preset_bundle->export_selections(*wxGetApp().app_config);
            if (keep_project_slots && remember_printer_config) {
                // Restore the process before matching materials. Slot indices and colours belong to the project.
                m_preset_bundle->restore_printer_process(*wxGetApp().app_config);
            }
            // A process change can replace a material or change the choices in
            // its menu. Only reload the dependent editor and all the cards if
            // that actually happened, or if there are edits to transfer.
            auto& materials = m_preset_bundle->filaments;
            Tab* material_tab = is_sidebar_process_preset(*this, m_type) && !delete_current &&
                !current_dirty && m_dependent_tabs.size() == 1 && m_dependent_tabs.front() == Preset::TYPE_FILAMENT
                ? wxGetApp().get_tab(Preset::TYPE_FILAMENT) : nullptr;
            const bool check_materials = material_tab && !materials.current_is_dirty() &&
                material_tab->m_cache_config.empty() && !material_tab->m_cached_type_parameter_layout &&
                !shared_nozzle_transfer_states().count(material_tab);
            const auto material_state = [&] {
                std::vector<std::pair<bool, bool>> availability;
                availability.reserve(materials.get_presets().size());
                for (const auto& preset : materials.get_presets())
                    availability.emplace_back(preset.is_visible, preset.is_compatible);
                return std::make_tuple(materials.get_selected_idx(), m_preset_bundle->filament_presets, std::move(availability));
            };
            const auto previous_materials = check_materials ? material_state() : decltype(material_state()){};
            m_preset_bundle->update_compatible(
                keep_project_slots && remember_printer_config ? PresetSelectCompatibleType::Always :
                    update_compatible_type(technology_changed, print_tab, (print_tab ? this : wxGetApp().get_tab(Preset::TYPE_PRINT))->m_show_incompatible_presets),
                keep_project_slots ? PresetSelectCompatibleType::Always :
                    update_compatible_type(technology_changed, false, wxGetApp().get_tab(Preset::TYPE_FILAMENT)->m_show_incompatible_presets),
                keep_project_slots);
            if (check_materials && previous_materials == material_state()) {
                m_dependent_tabs.clear();
                // Mixed rows can inherit settings from the new process.
                wxGetApp().plater()->sidebar().update_mixed_filament_panel(true);
            }
        }
        if (reset_nozzle_state) {
            // Cache transfers and page construction can notify the sidebar immediately.
            // Settle the target machine's sources and mapping before either can run.
            if (restore_printer_selections)
                m_preset_bundle->update_selections(*wxGetApp().app_config, printer_model_changed);
            m_preset_bundle->restore_nozzle_type_preset_edits(Preset::TYPE_PRINT);
            m_preset_bundle->restore_nozzle_type_preset_edits(Preset::TYPE_FILAMENT);
            restored_nozzle_state = m_preset_bundle->restore_nozzle_printer_switch_state(restore_printer_selections);
            if (!restored_nozzle_state) {
                m_preset_bundle->synchronize_nozzle_type_preset_sources();
                m_preset_bundle->initialize_project_filament_mapping();
            }
        }
        // Initialize the UI from the current preset.
        if (printer_tab)
            static_cast<TabPrinter*>(this)->update_pages();

        if (! is_selected && printer_tab)
        {
            /* There is a case, when :
             * after Config Wizard applying we try to select previously selected preset, but
             * in a current configuration this one:
             *  1. doesn't exist now,
             *  2. have another printer_technology
             * So, it is necessary to update list of dependent tabs
             * to the corresponding printer_technology
             */
            const PrinterTechnology printer_technology = m_presets->get_edited_preset().printer_technology();
            if (printer_technology == ptFFF && m_dependent_tabs.front() != Preset::Type::TYPE_PRINT)
                m_dependent_tabs = { Preset::Type::TYPE_PRINT, Preset::Type::TYPE_FILAMENT };
            else if (printer_technology == ptSLA && m_dependent_tabs.front() != Preset::Type::TYPE_SLA_PRINT)
                m_dependent_tabs = { Preset::Type::TYPE_SLA_PRINT, Preset::Type::TYPE_SLA_MATERIAL };
        }

        // check if there is something in the cache to move to the new selected preset
        apply_config_from_cache();
        
        // Legacy nozzle switches bypass the reset path above. Respect the
        // same decision here about restoring the target printer's palette.
        if (restore_printer_selections && !reset_nozzle_state)
            m_preset_bundle->update_selections(*wxGetApp().app_config, printer_model_changed);
        if (printer_tab && previous_printer.preset_name != m_presets->get_edited_preset().name) {
            m_preset_bundle->load_flush_multiplier(*wxGetApp().app_config);
            // A transferred printer edit may have changed the physical nozzle setup.
            if (reset_nozzle_state)
                m_preset_bundle->synchronize_nozzle_type_preset_sources();
            if (restored_nozzle_state)
                m_preset_bundle->revalidate_nozzle_printer_switch_mapping();
            else
                m_preset_bundle->initialize_project_filament_mapping();
        }
        std::vector<std::string> skipped;
        if (is_selected && !switch_edits.empty() && target_printer.preset_name == preset_name) {
            const auto &process = m_preset_bundle->prints.get_edited_preset().config;
            const auto *width = process.option<ConfigOptionFloat>("prime_tower_width");
            const double old_width = width ? width->value : 0.;
            try {
                skipped = m_preset_bundle->apply_printer_switch_edits(switch_edits);
            } catch (const ConfigurationError &error) {
                switch_edits.clear();
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": " << error.what();
                MessageDialog dialog(m_parent, wxString::FromUTF8(error.what()), _L("Error"), wxOK | wxICON_ERROR);
                dialog.ShowModal();
            }
            for (const auto &edit : switch_edits) {
                auto *tab = wxGetApp().get_tab(edit.first);
                if (edit.first == Preset::TYPE_PRINT) {
                    const auto *current = process.option<ConfigOptionFloat>("prime_tower_width");
                    if (current && current->value != old_width)
                        tab->on_value_change("prime_tower_width", current->value);
                }
                tab->update_dirty();
            }
        }
        if (remember_printer_config) {
            wxGetApp().preset_bundle->update_filament_presets = false;
            wxGetApp().plater()->sidebar().on_filaments_change(m_preset_bundle->filament_presets.size());
            wxGetApp().preset_bundle->update_filament_presets = true;
        }
        load_current_preset();

        if (!skipped.empty()) {
            wxString message = _L("Some changes to the following settings could not be transferred. The selected printer kept its original values for those changes.");
            for (const auto &key : skipped) {
                const auto *def = print_config_def.get(key);
                message += "\n";
                message += def && !def->label.empty() ? _L(def->label) : from_u8(key);
            }
            MessageDialog warning(m_parent, message, _L("Warning"), wxOK | wxICON_WARNING);
            warning.ShowModal();
        }

        // load_current_preset has now merged all dependent process caches.
        // A false -> false tower value still needs target-capability adaptation.
        if (printer_tab && (printer_model_changed || previous_in_plate_toolchange != current_printer_in_plate_toolchange()) &&
            m_presets->get_edited_preset().printer_technology() == ptFFF) {
            auto& process = m_preset_bundle->prints.get_edited_preset().config;
            const auto& system_process = prime_tower_system_config(m_preset_bundle->prints);
            const FlushOptionContext target{current_printer_in_plate_toolchange(), false};
            bool changed = adapt_flush_options_to_printer(process, previous_in_plate_toolchange, target, system_process);
            bool any_no_tower = no_tower_flush_capability(process.opt_bool("enable_prime_tower"), target.in_plate_toolchange);
            std::map<ModelObject*, std::vector<DynamicPrintConfig>> object_parents;
            std::map<ModelObject*, std::vector<PartPlate*>> object_plates;
            for (auto* plate : wxGetApp().plater()->get_partplate_list().get_plate_list()) {
                if (plate == nullptr) continue;
                if (adapt_flush_option_overrides(*plate->config(), process, previous_in_plate_toolchange, target, system_process)) {
                    plate->update_slice_result_valid_state(false);
                    changed = true;
                }
                DynamicPrintConfig plate_process = process;
                plate_process.apply(*plate->config());
                any_no_tower |= no_tower_flush_capability(plate_process.opt_bool("enable_prime_tower"), target.in_plate_toolchange);
                for (auto* object : plate->get_objects_on_this_plate()) {
                    object_parents[object].push_back(plate_process);
                    object_plates[object].push_back(plate);
                }
            }
            for (const auto& entry : object_parents) {
                DynamicPrintConfig overrides = entry.first->config.get();
                if (adapt_flush_object_overrides(overrides, entry.second, previous_in_plate_toolchange, target, system_process)) {
                    entry.first->config.assign_config(overrides);
                    for (auto* plate : object_plates.at(entry.first))
                        plate->update_slice_result_valid_state(false);
                    changed = true;
                }
            }
            if (any_no_tower)
                sync_multicolor_method_to_flush_into_skeleton(false, true);
            if (changed) {
                auto* print_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
                print_tab->update_dirty();
                print_tab->reload_config();
                wxGetApp().plater()->on_config_change(m_preset_bundle->full_config());
                wxGetApp().plater()->update();
            }
            if (changed || (!previous_in_plate_toolchange && any_no_tower)) {
                std::string message = _u8L("Flushing options were adapted to the target printer.");
                if (!previous_in_plate_toolchange && any_no_tower)
                    message += " " + std::string(_u8L("Newly available no-tower plates use skeleton flushing, with infill flushing off and support flushing set to the target process default."));
                else
                    message += " " + std::string(_u8L("Existing available no-tower selections are preserved; unavailable options cannot receive flushing."));
                wxGetApp().plater()->get_notification_manager()->push_notification(message);
            }
        }

        if (printer_model_changed && m_presets->get_edited_preset().printer_technology() == ptFFF) {
            // Recalculate after loading the target printer, filaments and nozzle topology.
            m_preset_bundle->project_config.option<ConfigOptionBool>("flush_volumes_changed")->value = false;
            const size_t filament_count = m_preset_bundle->filament_presets.size();
            for (size_t i = 0; i < filament_count; ++i)
                wxGetApp().plater()->sidebar().auto_calc_flushing_volumes(int(i), i + 1 == filament_count);
        }

        if (printer_tab && is_selected)
            m_preset_bundle->export_selections(*wxGetApp().app_config);

        if (delete_third_printer) {
            wxGetApp().CallAfter([filament_presets, process_presets]() {
                PresetBundle *preset_bundle     = wxGetApp().preset_bundle;
                std::string   old_filament_name = preset_bundle->filaments.get_edited_preset().name;
                std::string   old_process_name  = preset_bundle->prints.get_edited_preset().name;

                for (const Preset &preset : filament_presets) {
                    if (!preset.setting_id.empty()) {
                        wxGetApp().delete_preset_from_cloud(preset.setting_id);
                    }
                    BOOST_LOG_TRIVIAL(info) << "delete filament preset = " << preset.name << ", setting_id = " << preset.setting_id;
                    preset_bundle->filaments.delete_preset(preset.name);
                }

                for (const Preset &preset : process_presets) {
                    if (!preset.setting_id.empty()) {
                        wxGetApp().delete_preset_from_cloud(preset.setting_id);
                    }
                    BOOST_LOG_TRIVIAL(info) << "delete print preset = " << preset.name << ", setting_id = " << preset.setting_id;
                    preset_bundle->prints.delete_preset(preset.name);
                }

                preset_bundle->update_compatible(PresetSelectCompatibleType::Always);
                preset_bundle->filaments.select_preset_by_name(old_filament_name, true);
                preset_bundle->prints.select_preset_by_name(old_process_name, true);
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " old filament name is:" << old_filament_name << " old process name is: " << old_process_name;

            });
        }
        
    }

    wxGetApp().plater()->sidebar().show_auto_mapping(true);
    if (technology_changed)
        wxGetApp().mainframe->technology_changed();
    BOOST_LOG_TRIVIAL(info) << boost::format("select preset, exit");

    if (user_canceled)
        *user_canceled = canceled && dialog_canceled;
    return !canceled;
}

// If the current preset is dirty, the user is asked whether the changes may be discarded.
// if the current preset was not dirty, or the user agreed to discard the changes, 1 is returned.
bool Tab::may_discard_current_dirty_preset(PresetCollection* presets, const std::string& new_printer_name,
                                           bool no_transfer, std::vector<std::string>* switch_options, bool* user_canceled)
{
    if (presets == nullptr) presets = m_presets;
    if (wxGetApp().plater()->get_project_name() == _L("Untitled")) {
        if (CXCloudDataCenter::getInstance().getFirstSelectProcessPreset() && wxGetApp().get_user().bLogin &&
            wxGetApp().app_config->get("sync_user_preset") == "true" && CXCloudDataCenter::getInstance().isDownloadPresetFinished()) {
            BOOST_LOG_TRIVIAL(warning) << "SyncUserPresets Tab::may_discard_current_dirty_preset FirstSelectProcessPreset="
                                       << CXCloudDataCenter::getInstance().getFirstSelectProcessPreset()
                                       << ",bLogin=" << wxGetApp().get_user().bLogin
                                       << ",sync_user_preset=" << wxGetApp().app_config->get("sync_user_preset").c_str()
                                       << ", downloadPresetState=" << (int)CXCloudDataCenter::getInstance().getDownloadPresetState();
            return false;
        }
    }

    UnsavedChangesDialog dlg(m_type, presets, new_printer_name, no_transfer);
    if (dlg.ShowModal() == wxID_CANCEL) {
        if (user_canceled)
            *user_canceled = true;
        return false;
    }

    if (dlg.save_preset())  // save selected changes
    {
        if (presets->get_edited_preset().type == Preset::TYPE_PRINT) {
            m_nPrintUnsavedChanges = 0;
        }
        const std::vector<std::string>& unselected_options = dlg.get_unselected_options(presets->type());
        const std::string& name = dlg.get_preset_name();
        //BBS: add project embedded preset relate logic
        bool save_to_project = dlg.get_save_to_project_option();

        if (m_type == presets->type()) // save changes for the current preset from this tab
        {
            // revert unselected options to the old values
            presets->get_edited_preset().config.apply_only(presets->get_selected_preset().config, unselected_options);
            //BBS: add project embedded preset relate logic
            save_preset(name, false, save_to_project);
            //save_preset(name);
        }
        else
        {
            //BBS: add project embedded preset relate logic
            m_preset_bundle->save_changes_for_preset(name, presets->type(), unselected_options, save_to_project);
            //m_preset_bundle->save_changes_for_preset(name, presets->type(), unselected_options);

            // If filament preset is saved for multi-material printer preset,
            // there are cases when filament comboboxs are updated for old (non-modified) colors,
            // but in full_config a filament_colors option aren't.
            if (presets->type() == Preset::TYPE_FILAMENT && wxGetApp().extruders_edited_cnt() > 1)
                wxGetApp().plater()->force_filament_colors_update();
        }
    }
    else if (dlg.transfer_changes()) // move selected changes
    {
        if (presets->get_edited_preset().type == Preset::TYPE_PRINT) {
            m_nPrintUnsavedChanges = 2;
        }
        if (switch_options) {
            *switch_options = dlg.get_selected_options();
            return true;
        }
        std::vector<std::string> selected_options = dlg.get_selected_options();
        if (m_type == presets->type()) // move changes for the current preset from this tab
        {
            if (m_type == Preset::TYPE_PRINTER) {
                auto it = std::find(selected_options.begin(), selected_options.end(), "extruders_count");
                if (it != selected_options.end()) {
                    // erase "extruders_count" option from the list
                    selected_options.erase(it);
                    // cache the extruders count
                    static_cast<TabPrinter*>(this)->cache_extruder_cnt();
                }
            }

            // copy selected options to the cache from edited preset
            cache_config_diff(selected_options);
        }
        else
            wxGetApp().get_tab(presets->type())->cache_config_diff(selected_options);
    }

    return true;
}

#if AUTO_CONVERT_3MF
bool Tab::may_transfer_current_dirty_preset(PresetCollection* presets, const std::string& new_printer_name,
                                            bool no_transfer, std::vector<std::string>* switch_options)
{
    if (presets == nullptr)
        presets = m_presets;

    UnsavedChangesDialog dlg(m_type, presets, new_printer_name, no_transfer);

    // if (dlg.transfer_changes()) // move selected changes
    if (1) {
        if (presets->get_edited_preset().type == Preset::TYPE_PRINT) {
            m_nPrintUnsavedChanges = 2;
        }
        if (switch_options) {
            *switch_options = dlg.get_selected_options();
            return true;
        }
        std::vector<std::string> selected_options = dlg.get_selected_options();
        if (m_type == presets->type()) // move changes for the current preset from this tab
        {
            if (m_type == Preset::TYPE_PRINTER) {
                auto it = std::find(selected_options.begin(), selected_options.end(), "extruders_count");
                if (it != selected_options.end()) {
                    // erase "extruders_count" option from the list
                    selected_options.erase(it);
                    // cache the extruders count
                    static_cast<TabPrinter*>(this)->cache_extruder_cnt();
                }
            }

            // copy selected options to the cache from edited preset
            cache_config_diff(selected_options);
        } else
            wxGetApp().get_tab(presets->type())->cache_config_diff(selected_options);
    }

    return true;
}
#endif

void Tab::clear_pages()
{
    ParameterSwitchTrace trace("Tab.clear_pages", this);
    // invalidated highlighter, if any exists
    m_highlighter.invalidate();
    // clear pages from the controlls
    for (auto p : m_pages)
        p->clear();
    //BBS: clear page in Parent
    //m_page_sizer->Clear(true);
    m_parent->clear_page();

    // nulling pointers
    m_parent_preset_description_line = nullptr;
    m_detach_preset_btn = nullptr;

    m_compatible_printers.checkbox  = nullptr;
    m_compatible_printers.btn       = nullptr;

    m_compatible_prints.checkbox    = nullptr;
    m_compatible_prints.btn         = nullptr;
}

//BBS: GUI refactor: unselect current item
void Tab::unselect_tree_item()
{
    // BBS: bold selection
    const auto sel_item = m_tabctrl->GetSelection();
    m_last_select_item = sel_item;
    m_tabctrl->SetItemBold(sel_item, false);
    m_tabctrl->Unselect();
    m_active_page = nullptr;
}

// BBS: open/close this tab
void Tab::set_expanded(bool value)
{
    if (value) {
        if (m_presets_choice)
            m_main_sizer->Show(m_presets_choice);
        m_main_sizer->Show(m_tabctrl);
    }
    else {
        m_active_page = NULL;
        if (m_presets_choice)
            m_main_sizer->Hide(m_presets_choice);
        m_main_sizer->Hide(m_tabctrl);
    }
}

// BBS: new layout
void Tab::restore_last_select_item()
{
    auto item = m_last_select_item;
    if (item == -1)
        item = m_tabctrl->GetFirstVisibleItem();
    m_tabctrl->SelectItem(item);
}

void Tab::update_description_lines()
{
    if (m_active_page && m_active_page->title() == "Dependencies" && m_parent_preset_description_line)
        update_preset_description_line();
}

void Tab::activate_selected_page(std::function<void()> throw_if_canceled)
{
    if (!m_active_page)
        return;

    consume_pooled_window_dpi_mismatch();
    m_active_page->activate(m_mode, throw_if_canceled);
    // A page may be created after the dialog has moved to another monitor.
    // Refresh its controls only when the DPI changed or pooled controls came from another DPI.
    const wxSize current_dpi = m_page_view ? m_page_view->GetDPI() : GetDPI();
    const bool dpi_mismatch = consume_pooled_window_dpi_mismatch() ||
                              (m_last_page_dpi.x > 0 && m_last_page_dpi != current_dpi);
    m_last_page_dpi = current_dpi;
    if (dpi_mismatch)
        m_active_page->msw_rescale();
    update_changed_ui();
    update_description_lines();
    toggle_options();
    m_active_page->update_visibility(m_mode, true); // for taggle line
}

//BBS: GUI refactor
bool Tab::update_current_page_in_background(int& item)
{
    Page* page = nullptr;

    const auto selection = item >= 0 ? m_tabctrl->GetItemText(item) : "";
    for (auto p : m_pages)
        if (translate_category(p->title(), m_type) == selection)
        {
            page = p.get();
            break;
        }

    if (page == nullptr || m_active_page == page)
        return false;

    bool active_tab = false;
    if (wxGetApp().mainframe != nullptr && wxGetApp().mainframe->is_active_and_shown_tab(m_parent))
        active_tab = true;

    if (!active_tab || (!m_parent->is_active_and_shown_tab((wxPanel*)this)))
    {
        m_is_nonsys_values = page->m_is_nonsys_values;
        m_is_modified_values = page->m_is_modified_values;
        // BBS: not need active
        // m_active_page = page;

        // invalidated highlighter, if any exists
        m_highlighter.invalidate();

        // clear pages from the controlls
        // BBS: fix after new layout, clear page in backgroud
        for (auto p : m_pages)
            p->clear();
        if (m_parent->is_active_and_shown_tab((wxPanel*)this))
            m_parent->clear_page();

        update_undo_buttons();

        // BBS: this is not used, because we not SelectItem in background
        //todo: update selected item of tree_ctrl
        // wxTreeItemData item_data;
        // m_tabctrl->SetItemData(item, &item_data);

        return false;
    }

    return true;
}

//BBS: GUI refactor
bool Tab::tree_sel_change_delayed(wxCommandEvent& event)
{
    ParameterSwitchTrace trace("Tab.page_switch", this);
    // The issue apparently manifests when Show()ing a window with overlay scrollbars while the UI is frozen. For this reason,
    // we will Thaw the UI prematurely on Linux. This means destroing the no_updates object prematurely.
#ifdef __linux__
    std::unique_ptr<wxWindowUpdateLocker> no_updates(new wxWindowUpdateLocker(this));
#else
    /* On Windows we use DoubleBuffering during rendering,
     * so on Window is no needed to call a Freeze/Thaw functions.
     * But under OSX (builds compiled with MacOSX10.14.sdk) wxStaticBitmap rendering is broken without Freeze/Thaw call.
     */
//#ifdef __WXOSX__  // Use Freeze/Thaw to avoid flickering during clear/activate new page
//    wxWindowUpdateLocker noUpdates(this);
//#endif
#endif

    //BBS: GUI refactor
    Page* page = nullptr;
    const auto sel_item = m_tabctrl->GetSelection();
    // BBS: bold selection
    //OutputDebugStringA("tree_sel_change_delayed ");
    //OutputDebugStringA(m_title.c_str());
    m_tabctrl->SetItemBold(sel_item, true);
    const auto selection = sel_item >= 0 ? m_tabctrl->GetItemText(sel_item) : "";
    //OutputDebugString(selection);
    //OutputDebugStringA("\n");
    for (auto p : m_pages)
        if (translate_category(p->title(), m_type) == selection)
        {
            page = p.get();
            m_is_nonsys_values = page->m_is_nonsys_values;
            m_is_modified_values = page->m_is_modified_values;
            break;
        }

    //BBS: GUI refactor
    if (page == nullptr)
    {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format("can not find page with current selection %1%\n") % selection;
        return false;
    }
    void* item_data = m_tabctrl->GetItemData(sel_item);
    if (item_data)
    {
        //from update_current_page_in_background in not active tab
        m_tabctrl->SetItemData(sel_item, NULL);
        return false;
    }

    if (!m_parent->is_active_and_shown_tab((wxPanel*)this))
    {
        m_page_view->Freeze();
        clear_previous_tab(m_parent, this);
        m_active_page = page;
        // BBS: not changed
        // update_undo_buttons();
        this->OnActivate();
        m_parent->set_active_tab(this);

        m_page_view->Thaw();
        return false;
    }

    //process logic in the same tab when select treeCtrlItem
    if (m_active_page == page)
        return false;

    Page* previous_page = m_active_page;
    m_active_page = page;
    update_process_extruder_switch_visibility();

    auto throw_if_canceled = std::function<void()>([this](){
#ifdef WIN32
            //BBS: GUI refactor
            //TODO: remove this call currently, after refactor, there is Paint event in the queue
            //this call will cause OnPaint immediately, which will cause crash
            //wxCheckForInterrupt(m_tabctrl);
            if (m_page_switch_planned)
                throw UIBuildCanceled();
#else // WIN32
            (void)this; // silence warning
#endif
        });

    const bool reuse_pages = previous_page && is_sidebar_process_preset(*this, m_type);
    wxWindowUpdateLocker view_updates;
#ifdef __WXMSW__
    // Freeze() walks every descendant, including all hidden categories.
    // Suspend just the visible scroll surface until the new layout is ready.
    HWND surface = reuse_pages && !m_page_view->IsFrozen() && m_page_view->IsShownOnScreen()
        ? m_page_view->GetHandle() : nullptr;
    ScopeGuard restore_redraw([surface] {
        if (surface) {
            ::SendMessage(surface, WM_SETREDRAW, TRUE, 0);
            ::RedrawWindow(surface, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME | RDW_ERASE | RDW_ALLCHILDREN);
        }
    });
    if (surface)
        ::SendMessage(surface, WM_SETREDRAW, FALSE, 0);
    else
#endif
        view_updates.Lock(m_page_view);

    try {
        // Keep the sidebar's fixed process categories in the shared sizer.
        // Switching tabs still releases the entire view via clear_pages().
        if (reuse_pages) {
            m_highlighter.invalidate();
            for (const auto& group : previous_page->m_optgroups)
                if (group->is_activated())
                    group->Hide();
        } else {
            clear_pages();
        }
        throw_if_canceled();

        //BBS: GUI refactor
        if (wxGetApp().mainframe!=nullptr && wxGetApp().mainframe->is_active_and_shown_tab(m_parent))
            activate_selected_page(throw_if_canceled);

        #ifdef __linux__
            no_updates.reset(nullptr);
        #endif

        // BBS: not changed
        // update_undo_buttons();
        throw_if_canceled();

        // On macOS, Page::update_visibility() leaves the new controls at their initial size.
        if (wxOSX || !m_active_page || !m_active_page->get_show()) {
            if (auto* scrolled_window = dynamic_cast<wxScrolledWindow*>(m_page_view))
                scrolled_window->FitInside();
            m_page_view->Layout();
        }
        throw_if_canceled();
    } catch (const UIBuildCanceled&) {
        clear_pages();
        return true;
    }

    return false;
}

void Tab::OnKeyDown(wxKeyEvent& event)
{
    if (event.GetKeyCode() == WXK_TAB)
        m_tabctrl->Navigate(event.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
    else
        event.Skip();
}

void Tab::compare_preset()
{
    wxGetApp().mainframe->diff_dialog->show(m_type);
}

void Tab::transfer_options(const std::string &name_from, const std::string &name_to, std::vector<std::string> options,
                           const DynamicPrintConfig* source_printer, const DynamicPrintConfig* target_printer)
{
    if (options.empty())
        return;

    Preset* preset_from = m_presets->find_preset(name_from);
    Preset* preset_to = m_presets->find_preset(name_to);
    if (!preset_from || !preset_to)
        return;

    if (m_type == Preset::TYPE_PRINTER) {
         auto it = std::find(options.begin(), options.end(), "extruders_count");
         if (it != options.end()) {
             // erase "extruders_count" option from the list
             options.erase(it);
             // cache the extruders count
             static_cast<TabPrinter*>(this)->cache_extruder_cnt(&preset_from->config);
         }
    }
    cache_config_diff(options, &preset_from->config, source_printer);

    if (name_to != m_presets->get_edited_preset().name )
        select_preset(preset_to->name);

    apply_config_from_cache();
    load_current_preset();
}

// Save the current preset into file.
// This removes the "dirty" flag of the preset, possibly creates a new preset under a new name,
// and activates the new preset.
// Wizard calls save_preset with a name "My Settings", otherwise no name is provided and this method
// opens a Slic3r::GUI::SavePresetDialog dialog.
//BBS: add project embedded preset relate logic
void Tab::save_preset(std::string name /*= ""*/, bool detach, bool save_to_project, bool from_input, std::string input_name, bool isSave/*= false*/)
{
    // since buttons(and choices too) don't get focus on Mac, we set focus manually
    // to the treectrl so that the EVT_* events are fired for the input field having
    // focus currently.is there anything better than this ?
//!	m_tabctrl->OnSetFocus();
    if (from_input) {
        SavePresetDialog dlg(m_parent, m_type, detach ? _u8L("Detached") : "", isSave);
        dlg.Show(false);
        dlg.input_name_from_other(input_name);
        wxCommandEvent evt(wxEVT_TEXT, GetId());
        dlg.GetEventHandler()->ProcessEvent(evt);
        dlg.confirm_from_other();
        name = input_name;
    }

    if (name.empty()) {
        SavePresetDialog dlg(m_parent, m_type, detach ? _u8L("Detached") : "", isSave);
        if (!m_just_edit) {
            if (dlg.ShowModal() != wxID_OK)
                return;
        }
        name = dlg.get_name();
        if (name.empty())
            return;
        //BBS: add project embedded preset relate logic
        save_to_project = dlg.get_save_to_project_selection(m_type);
    }

    //BBS record current preset name
    std::string curr_preset_name = m_presets->get_edited_preset().name;

    bool exist_preset = false;
    Preset* new_preset = m_presets->find_preset(name, false);
    if (new_preset) {
        exist_preset = true;
    }

    // Save the preset into Slic3r::data_dir / presets / section_name / preset_name.ini
    m_presets->save_current_preset(name, detach, save_to_project);

    //BBS create new settings
    new_preset = m_presets->find_preset(name, false, true);
    //Preset* preset = &m_presets.preset(it - m_presets.begin(), true);
    if (!new_preset) {
        BOOST_LOG_TRIVIAL(info) << "create new preset failed";
        return;
    }
    if (exist_preset) {
        new_preset->sync_info = "update";
        BOOST_LOG_TRIVIAL(info) << "sync_preset: update preset = " << new_preset->name;
    }
    else {
        new_preset->sync_info = "create";
        if (wxGetApp().is_user_login())
            new_preset->user_id = wxGetApp().getAgent()->get_user_id();
        BOOST_LOG_TRIVIAL(info) << "sync_preset: create preset = " << new_preset->name;
    }
    new_preset->save_info();
    if (m_type == Preset::TYPE_PRINT)
        m_preset_bundle->remember_single_nozzle_process(*wxGetApp().app_config);
  

    // Mark the print & filament enabled if they are compatible with the currently selected preset.
    // If saving the preset changes compatibility with other presets, keep the now incompatible dependent presets selected, however with a "red flag" icon showing that they are no more compatible.
    m_preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
    // Add the new item into the UI component, remove dirty flags and activate the saved item.
    update_tab_ui();

    // Update the selection boxes at the plater.
    on_presets_changed();

    //BBS if create a new prset name, preset changed from preset name to new preset name
    if (!exist_preset) {
        wxGetApp().plater()->sidebar().update_presets_from_to(m_type, curr_preset_name, new_preset->name);
    }

    // If current profile is saved, "delete preset" button have to be enabled
    m_btn_delete_preset->Hide();
    m_btn_delete_preset->GetParent()->Layout();

    if (m_type == Preset::TYPE_PRINTER)
        static_cast<TabPrinter*>(this)->m_initial_extruders_count = static_cast<TabPrinter*>(this)->m_extruders_count;

    // Parent preset is "default" after detaching, so we should to update UI values, related on parent preset
    if (detach)
        update_ui_items_related_on_parent_preset(m_presets->get_selected_preset_parent());

    update_changed_ui();

    /* If filament preset is saved for multi-material printer preset,
     * there are cases when filament comboboxs are updated for old (non-modified) colors,
     * but in full_config a filament_colors option aren't.*/
    if (m_type == Preset::TYPE_FILAMENT && wxGetApp().extruders_edited_cnt() > 1)
        wxGetApp().plater()->force_filament_colors_update();

    {
        // Profile compatiblity is updated first when the profile is saved.
        // Update profile selection combo boxes at the depending tabs to reflect modifications in profile compatibility.
        std::vector<Preset::Type> dependent;
        switch (m_type) {
        case Preset::TYPE_PRINT:
            dependent = { Preset::TYPE_FILAMENT };
            break;
        case Preset::TYPE_SLA_PRINT:
            dependent = { Preset::TYPE_SLA_MATERIAL };
            break;
        case Preset::TYPE_PRINTER:
            if (static_cast<const TabPrinter*>(this)->m_printer_technology == ptFFF)
                dependent = { Preset::TYPE_PRINT, Preset::TYPE_FILAMENT };
            else
                dependent = { Preset::TYPE_SLA_PRINT, Preset::TYPE_SLA_MATERIAL };
            break;
        default:
            break;
        }
        for (Preset::Type preset_type : dependent)
            wxGetApp().get_tab(preset_type)->update_tab_ui();
    }

    // update preset comboboxes in DiffPresetDlg
    wxGetApp().mainframe->diff_dialog->update_presets(m_type);
    CXCloudDataCenter::getInstance().setTokenInvalid(true);
}

// Called for a currently selected preset.
bool Tab::delete_preset(const std::string& next_preset)
{
    auto current_preset = m_presets->get_selected_preset();
    if (current_preset.is_default || (m_type == Preset::TYPE_FILAMENT && current_preset.is_system))
        return false;

    //BBS: add project embedded preset logic and refine is_external
    std::string action =  _utf8(L("Delete"));
    //std::string action = current_preset.is_external ? _utf8(L("remove")) : _utf8(L("delete"));
    // TRN  remove/delete
    wxString msg;
    bool     confirm_delete_third_party_printer = false;
    bool     is_base_preset                 = false;
    if (m_presets->get_preset_base(current_preset) == &current_preset) { //root preset
        is_base_preset = true;
        if (current_preset.type == Preset::Type::TYPE_PRINTER && !current_preset.is_system) { //Customize third-party printers
            Preset &current_preset = m_presets->get_selected_preset();
            int filament_preset_num    = 0;
            int process_preset_num     = 0;
            for (const Preset &preset : m_preset_bundle->filaments.get_presets()) {
                if (preset.is_compatible && !preset.is_default) { filament_preset_num++; }
            }
            for (const Preset &preset : m_preset_bundle->prints.get_presets()) {
                if (preset.is_compatible && !preset.is_default) { process_preset_num++; }
            }

            DeleteConfirmDialog
                dlg(parent(), wxString(SLIC3R_APP_FULL_NAME) + " - " + _L("Delete"),
                    wxString::Format(_L("%d Filament Preset and %d Process Preset is attached to this printer. Those presets would be deleted if the printer is deleted."),
                                     filament_preset_num, process_preset_num));
            int res = dlg.ShowModal();
            if (res != wxID_OK) return false;
            confirm_delete_third_party_printer = true;
        }
        int count = 0;
        wxString presets;
        for (auto &preset2 : *m_presets)
            if (preset2.inherits() == current_preset.name) {
                ++count;
                presets += "\n - " + preset2.name;
            }
        if (count > 0) {
            msg = _L("Presets inherited by other presets can not be deleted!");
            msg += "\n";
            msg += _L_PLURAL("The following presets inherit this preset.",
                            "The following preset inherits this preset.", count);
            wxString title = from_u8((boost::format(_utf8(L("%1% Preset"))) % action).str()); // action + _(L(" Preset"));
            MessageDialog(parent(), msg + presets, title, wxOK | wxICON_ERROR).ShowModal();
            return false;
        }
    }

    BOOST_LOG_TRIVIAL(info) << boost::format("delete preset %1%, setting_id %2%, user_id %3%, base_id %4%, sync_info %5%, type %6%")
        %current_preset.name%current_preset.setting_id%current_preset.user_id%current_preset.base_id%current_preset.sync_info
        %Preset::get_type_string(m_type);
    PhysicalPrinterCollection& physical_printers = m_preset_bundle->physical_printers;

    if (m_type == Preset::TYPE_PRINTER && !physical_printers.empty())
    {
        // Check preset for delete in physical printers
        // Ask a customer about next action, if there is a printer with just one preset and this preset is equal to delete
        std::vector<std::string> ph_printers        = physical_printers.get_printers_with_preset(current_preset.name);
        std::vector<std::string> ph_printers_only   = physical_printers.get_printers_with_only_preset(current_preset.name);

        //if (!ph_printers.empty()) {
        //    msg += _L_PLURAL("The physical printer below is based on the preset, you are going to delete.",
        //                        "The physical printers below are based on the preset, you are going to delete.", ph_printers.size());
        //    for (const std::string& printer : ph_printers)
        //        msg += "\n    \"" + from_u8(printer) + "\",";
        //    msg.RemoveLast();
        //    msg += "\n" + _L_PLURAL("Note, that the selected preset will be deleted from this printer too.",
        //                            "Note, that the selected preset will be deleted from these printers too.", ph_printers.size()) + "\n\n";
        //}

        //if (!ph_printers_only.empty()) {
        //    msg += _L_PLURAL("The physical printer below is based only on the preset, you are going to delete.",
        //                        "The physical printers below are based only on the preset, you are going to delete.", ph_printers_only.size());
        //    for (const std::string& printer : ph_printers_only)
        //        msg += "\n    \"" + from_u8(printer) + "\",";
        //    msg.RemoveLast();
        //    msg += "\n" + _L_PLURAL("Note, that this printer will be deleted after deleting the selected preset.",
        //                            "Note, that these printers will be deleted after deleting the selected preset.", ph_printers_only.size()) + "\n\n";
        //}
        if (!ph_printers.empty() || !ph_printers_only.empty()) {
            msg += _L_PLURAL("Following preset will be deleted too.", "Following presets will be deleted too.", ph_printers.size() + ph_printers_only.size());
            for (const std::string &printer : ph_printers) msg += "\n    \"" + from_u8(printer) + "\",";
            for (const std::string &printer : ph_printers_only) msg += "\n    \"" + from_u8(printer) + "\",";
            msg.RemoveLast();
            // msg += "\n" + _L_PLURAL("Note, that the selected preset will be deleted from this printer too.",
            //                        "Note, that the selected preset will be deleted from these printers too.", ph_printers.size()) + "\n\n";
        }
    }

    if (is_base_preset && (current_preset.type == Preset::Type::TYPE_FILAMENT) && action == _utf8(L("Delete"))) {
        msg += from_u8(_u8L("Are you sure to delete the selected preset? \nIf the preset corresponds to a filament currently in use on your printer, please reset the filament information for that slot."));
    } else {
        msg += from_u8((boost::format(_u8L("Are you sure to %1% the selected preset?")) % action).str());
    }

    //BBS: add project embedded preset logic and refine is_external
    action =  _utf8(L("Delete"));
    //action = current_preset.is_external ? _utf8(L("Remove")) : _utf8(L("Delete"));
    // TRN  Remove/Delete
    wxString title = from_u8((boost::format(_utf8(L("%1% Preset"))) % action).str());  //action + _(L(" Preset"));
    if (!confirm_delete_third_party_printer &&
        MessageDialog(parent(), msg, title, wxYES_NO | wxNO_DEFAULT).ShowModal() != wxID_YES)
        return false;

    // The modal loop may have processed an update to the preset collection.
    if (m_presets->get_selected_preset_name() != current_preset.name)
        return false;
    
    // if we just delete preset from the physical printer
    if (m_presets_choice->is_selected_physical_printer()) {
        PhysicalPrinter& printer = physical_printers.get_selected_printer();

        // just delete this preset from the current physical printer
        printer.delete_preset(m_presets->get_edited_preset().name);
        // select first from the possible presets for this printer
        physical_printers.select_printer(printer);

        return this->select_preset(physical_printers.get_selected_printer_preset_name());
    }

    // delete selected preset from printers and printer, if it's needed
    if (m_type == Preset::TYPE_PRINTER && !physical_printers.empty())
        physical_printers.delete_preset_from_printers(current_preset.name);

    // Select will handle of the preset dependencies, of saving & closing the depending profiles, and
    // finally of deleting the preset.
    try {
        if (!this->select_preset(next_preset, true))
            return false;
    } catch (...) {
        BOOST_LOG_TRIVIAL(error) << "delete preset failed";
        return false;
    }
    CXCloudDataCenter::getInstance().setTokenInvalid(true);

    BOOST_LOG_TRIVIAL(info) << boost::format("delete preset finished");
    return true;
}

void Tab::toggle_show_hide_incompatible()
{
    m_show_incompatible_presets = !m_show_incompatible_presets;
    if (m_presets_choice)
        m_presets_choice->set_show_incompatible_presets(m_show_incompatible_presets);
    update_show_hide_incompatible_button();
    update_tab_ui();
}

void Tab::update_show_hide_incompatible_button()
{
    //BBS: GUI refactor
    /*m_btn_hide_incompatible_presets->SetBitmap_(m_show_incompatible_presets ?
        m_bmp_show_incompatible_presets : m_bmp_hide_incompatible_presets);
    m_btn_hide_incompatible_presets->SetToolTip(m_show_incompatible_presets ?
        "Both compatible an incompatible presets are shown. Click to hide presets not compatible with the current printer." :
        "Only compatible presets are shown. Click to show both the presets compatible and not compatible with the current printer.");*/
}

void Tab::update_ui_from_settings()
{
    // Show the 'show / hide presets' button only for the print and filament tabs, and only if enabled
    // in application preferences.
    m_show_btn_incompatible_presets = true;
    bool show = m_show_btn_incompatible_presets && m_type != Slic3r::Preset::TYPE_PRINTER;
    //BBS: GUI refactor
    //Layout();
    if (m_parent && m_parent->is_active_and_shown_tab((wxPanel*)this))
        m_parent->Layout();
    //show ? m_btn_hide_incompatible_presets->Show() :  m_btn_hide_incompatible_presets->Hide();
    // If the 'show / hide presets' button is hidden, hide the incompatible presets.
    if (show) {
        update_show_hide_incompatible_button();
    }
    else {
        if (m_show_incompatible_presets) {
            m_show_incompatible_presets = false;
            update_tab_ui();
        }
    }
}

void Tab::create_line_with_widget(ConfigOptionsGroup* optgroup, const std::string& opt_key, const std::string& path, widget_t widget)
{
    Line line = optgroup->create_single_option_line(opt_key);
    line.widget = widget;
    line.label_path = path;

    // set default undo ui
    line.set_undo_bitmap(&m_bmp_white_bullet);
    line.set_undo_to_sys_bitmap(&m_bmp_white_bullet);
    line.set_undo_tooltip(&m_tt_white_bullet);
    line.set_undo_to_sys_tooltip(&m_tt_white_bullet);
    line.set_label_colour(&m_default_text_clr);

    optgroup->append_line(line);
}

// Return a callback to create a Tab widget to mark the preferences as compatible / incompatible to the current printer.
wxSizer* Tab::compatible_widget_create(wxWindow* parent, PresetDependencies &deps)
{
    deps.checkbox = new wxCheckBox(parent, wxID_ANY, _(L("All")));
    deps.checkbox->SetFont(Slic3r::GUI::wxGetApp().normal_font());
    wxGetApp().UpdateDarkUI(deps.checkbox, false, true);
    deps.btn = new ScalableButton(parent, wxID_ANY, "printer", from_u8((boost::format(" %s %s") % _utf8(L("Set")) % std::string(dots.ToUTF8())).str()),
                                  wxDefaultSize, wxDefaultPosition, wxBU_LEFT | wxBU_EXACTFIT, true);
    deps.btn->SetFont(Slic3r::GUI::wxGetApp().normal_font());
    deps.btn->SetSize(deps.btn->GetBestSize());

    auto sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add((deps.checkbox), 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add((deps.btn), 0, wxALIGN_CENTER_VERTICAL);

    deps.checkbox->Bind(wxEVT_CHECKBOX, ([this, &deps](wxCommandEvent e)
    {
        deps.btn->Enable(! deps.checkbox->GetValue());
        // All printers have been made compatible with this preset.
        if (deps.checkbox->GetValue())
            this->load_key_value(deps.key_list, std::vector<std::string> {});
        this->get_field(deps.key_condition)->toggle(deps.checkbox->GetValue());
        this->update_changed_ui();
    }) );

    deps.btn->Bind(wxEVT_BUTTON, ([this, parent, &deps](wxCommandEvent e)
    {
        // Collect names of non-default non-external profiles.
        PrinterTechnology printer_technology = m_preset_bundle->printers.get_edited_preset().printer_technology();
        PresetCollection &depending_presets  = (deps.type == Preset::TYPE_PRINTER) ? m_preset_bundle->printers :
                (printer_technology == ptFFF) ? m_preset_bundle->prints : m_preset_bundle->sla_prints;
        wxArrayString presets;
        for (size_t idx = 0; idx < depending_presets.size(); ++ idx)
        {
            Preset& preset = depending_presets.preset(idx);
            //BBS: add project embedded preset logic and refine is_external
            bool add = ! preset.is_default;
            //bool add = ! preset.is_default && ! preset.is_external;
            if (add && deps.type == Preset::TYPE_PRINTER)
                // Only add printers with the same technology as the active printer.
                add &= preset.printer_technology() == printer_technology;
            if (add)
                presets.Add(from_u8(preset.name));
        }

        MultiChoiceDialog dlg(parent, deps.dialog_title, deps.dialog_label, presets);
        // Collect and set indices of depending_presets marked as compatible.
        wxArrayInt selections;
        auto *compatible_printers = dynamic_cast<const ConfigOptionStrings*>(m_config->option(deps.key_list));
        if (compatible_printers != nullptr)
            for (auto preset_name : compatible_printers->values)
                for (size_t idx = 0; idx < presets.GetCount(); ++idx)
                    if (presets[idx] == preset_name) {
                        selections.Add(idx);
                        break;
                    }
        dlg.SetSelections(selections);
        std::vector<std::string> value;
        // Show the dialog.
        if (dlg.ShowModal() == wxID_OK) {
            selections.Clear();
            selections = dlg.GetSelections();
            for (auto idx : selections)
                value.push_back(presets[idx].ToUTF8().data());
            if (value.empty()) {
                deps.checkbox->SetValue(1);
                deps.btn->Disable();
            }
            // All depending_presets have been made compatible with this preset.
            this->load_key_value(deps.key_list, value);
            this->update_changed_ui();
        }
    }));

    return sizer;
}

// Return a callback to create a TabPrinter widget to edit bed shape
wxSizer* TabPrinter::create_bed_shape_widget(wxWindow* parent)
{
    wxWindow* btn = nullptr;
    if (preset_parameter_surface(parent)) {
        btn = new ParameterSettingsButton(parent, _L("Set") + dots);
    } else {
        btn = new ScalableButton(parent, wxID_ANY, "printer", " " + _(L("Set")) + " " + dots,
            wxDefaultSize, wxDefaultPosition, wxBU_LEFT | wxBU_EXACTFIT, true);
        btn->SetFont(wxGetApp().normal_font());
        btn->SetSize(btn->GetBestSize());
    }

    auto sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(btn, 0, wxALIGN_CENTER_VERTICAL);

    btn->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) {
            bool  is_configed_by_BBL = CrealityBedModelMapping::bed_model_path_for_preset(m_preset_bundle->printers.get_edited_preset()).size() > 0;
            BedShapeDialog dlg(this);
            dlg.build_dialog(*m_config->option<ConfigOptionPoints>("printable_area"),
                *m_config->option<ConfigOptionString>("bed_custom_texture"),
                *m_config->option<ConfigOptionString>("bed_custom_model"));
            if (dlg.ShowModal() == wxID_OK) {
                const std::vector<Vec2d>& shape = dlg.get_shape();
                const std::string& custom_texture = dlg.get_custom_texture();
                const std::string& custom_model = dlg.get_custom_model();
                if (!shape.empty())
                {
                    load_key_value("printable_area", shape);
                    load_key_value("bed_custom_texture", custom_texture);
                    load_key_value("bed_custom_model", custom_model);
                    update_changed_ui();
                }
            on_presets_changed();

            }
        }));

    {
        Search::OptionsSearcher& searcher = wxGetApp().sidebar().get_searcher();
        const Search::GroupAndCategory& gc = searcher.get_group_and_category("printable_area");
        searcher.add_key("bed_custom_texture", m_type, gc.group, gc.category);
        searcher.add_key("bed_custom_model", m_type, gc.group, gc.category);
    }

    return sizer;
}

void TabPrinter::cache_extruder_cnt(const DynamicPrintConfig* config/* = nullptr*/)
{
    const DynamicPrintConfig& cached_config = config ? *config : m_presets->get_edited_preset().config;
    if (Preset::printer_technology(cached_config) == ptSLA)
        return;

    // get extruders count 
    auto* nozzle_diameter = dynamic_cast<const ConfigOptionFloats*>(cached_config.option("nozzle_diameter"));
    m_cache_extruder_count = nozzle_diameter->values.size(); //m_extruders_count;
}

bool TabPrinter::apply_extruder_cnt_from_cache()
{
    if (m_presets->get_edited_preset().printer_technology() == ptSLA)
        return false;

    if (m_cache_extruder_count > 0) {
        auto& printer = m_presets->get_edited_preset();
        printer.set_num_extruders(m_cache_extruder_count);
        m_cache_extruder_count = 0;
        return true;
    }
    return false;
}

void TabPrinter::changedSelectPrint(size_t selection)
{
    if (!m_presets_choice->selection_is_changed_according_to_physical_printers()) {
        if (m_type == Preset::TYPE_PRINTER && !m_presets_choice->is_selected_physical_printer())
            m_preset_bundle->physical_printers.unselect_printer();

        // select preset
        const std::string name = m_presets_choice->preset_name_for_item(selection);
        select_preset(name.empty() ? Preset::remove_suffix_modified(into_u8(m_presets_choice->GetString(selection))) : name);
    }
}

bool TabPrinter::changedSelectPrint(std::string presetName)
{
    m_preset_bundle->physical_printers.unselect_printer();
    // select preset
    std::string preset_name = presetName;
    bool optRes = select_preset(Preset::remove_suffix_modified(preset_name));
    return optRes;
}

void TabPrinter::create_preset_tab()
{
    Bind(wxEVT_DESTROY, [this](wxWindowDestroyEvent& event) {
        printer_nozzle_variant_ui_states().erase(this);
        shared_nozzle_transfer_states().erase(this);
        event.Skip();
    });
#ifdef __WXGTK__
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetDoubleBuffered(true);
    Bind(wxEVT_ERASE_BACKGROUND, [](wxEraseEvent&) {});
#endif
    //move to ParamsPanel
/*#ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif //__WINDOWS__*/
    auto panel = this;

    m_preset_bundle = wxGetApp().preset_bundle;

    // Vertical sizer to hold the choice menu and the rest of the page.
/*#ifdef __WXOSX__
    auto  *main_sizer = new wxBoxSizer(wxVERTICAL);
    main_sizer->SetSizeHints(this);
    this->SetSizer(main_sizer);

    // Create additional panel to Fit() it from OnActivate()
    // It's needed for tooltip showing on OSX
    m_tmp_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL);
    auto panel = m_tmp_panel;
    auto  sizer = new wxBoxSizer(wxVERTICAL);
    m_tmp_panel->SetSizer(sizer);
    m_tmp_panel->Layout();

    main_sizer->Add(m_tmp_panel, 1, wxEXPAND | wxALL, 0);
#else
    Tab *panel = this;
    auto  *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->SetSizeHints(panel);
    panel->SetSizer(sizer);
#endif //__WXOSX__*/

// BBS: model config
    if (m_type < Preset::TYPE_COUNT) {
        // preset chooser
        m_presets_choice = new TabPresetComboBox(panel, m_type);
        m_presets_choice->SetSize(0, 0);
        m_presets_choice->Hide();
        // m_presets_choice->SetFont(Label::Body_10); // BBS
        m_presets_choice->set_selection_changed_function([this](int selection) {
            changedSelectPrint(size_t(selection));
        });
    }

    //printType
    auto color = wxSystemSettings::GetColour(wxSYS_COLOUR_WINDOW);

    //buttons
    m_scaled_buttons.reserve(6);
    m_scaled_bitmaps.reserve(4);

    m_top_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize);
    // BBS: open this tab by select first
    m_top_panel->SetBackgroundColour(settings_panel_background(m_top_panel, preset_top_panel_colour()));
    m_top_panel->Bind(wxEVT_LEFT_UP, [this](auto& e) {
        restore_last_select_item();
        });


    //add_scaled_button(panel, &m_btn_compare_preset, "compare");
    add_border_hover_icon(m_top_panel, &m_btn_save_preset, "save", wxSize(FromDIP(24), FromDIP(24)));
    add_border_hover_icon(m_top_panel, &m_btn_delete_preset, "cross", wxSize(FromDIP(24), FromDIP(24)));
    m_btn_save_preset->Hide();
    //if (m_type == Preset::Type::TYPE_PRINTER)
    //    add_scaled_button(panel, &m_btn_edit_ph_printer, "cog");

    m_show_incompatible_presets = false;
    add_scaled_bitmap(this, m_bmp_show_incompatible_presets, "flag_red");
    add_scaled_bitmap(this, m_bmp_hide_incompatible_presets, "flag_green");

    //add_scaled_button(panel, &m_btn_hide_incompatible_presets, m_bmp_hide_incompatible_presets.name());

    //m_btn_compare_preset->SetToolTip(_L("Compare presets"));
    // TRN "Save current Settings"
    m_btn_save_preset->SetToolTip(wxString::Format(_L("Save current %s"), m_title));
    m_btn_delete_preset->SetToolTip(_(L("Delete this preset1")));
    m_btn_delete_preset->Hide();

    /*add_scaled_button(panel, &m_question_btn, "question");
    m_question_btn->SetToolTip(_(L("Hover the cursor over buttons to find more information \n"
                                   "or click this button.")));

    add_scaled_button(panel, &m_search_btn, "search");
    m_search_btn->SetToolTip(format_wxstr(_L("Search in settings [%1%]"), "Ctrl+F"));*/

    // Bitmaps to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_lock, "unlock_normal");
    add_scaled_bitmap(this, m_bmp_value_unlock, "lock_normal");
    m_bmp_non_system = &m_bmp_white_bullet;
    // Bitmaps to be shown on the "Undo user changes" button next to each input field.
    add_scaled_bitmap(this, m_bmp_value_revert, "undo");
    add_scaled_bitmap(this, m_bmp_white_bullet, "dot");
    // Bitmap to be shown on the "edit" button before to each editable input field.
    add_scaled_bitmap(this, m_bmp_edit_value, "edit");

    set_tooltips_text();

    create_preset_undo_button();
    add_scaled_button(m_top_panel, &m_undo_to_sys_btn, m_bmp_white_bullet.name());
    add_border_hover_icon(m_top_panel, &m_btn_search, preset_search_icon_name(), wxSize(FromDIP(24), FromDIP(24)));
    m_btn_search->SetToolTip(_L("Search in preset"));

    //search input
    m_search_item = new StaticBox(m_top_panel);
    StateColor box_colour(std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    StateColor box_border_colour(std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Normal));

    m_search_item->SetBackgroundColor(box_colour);
    m_search_item->SetBorderColor(box_border_colour);
    m_search_item->SetCornerRadius(5);


    //StateColor::darkModeColorFor(wxColour(238, 238, 238)), wxDefaultPosition, wxSize(m_top_panel->GetSize().GetWidth(), 3 * wxGetApp().em_unit()), 8);
    auto search_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_search_input = new TextInput(m_search_item, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(200), FromDIP(30)), 0 | wxBORDER_NONE);
    m_search_input->SetBackgroundColour(wxColour(238, 238, 238));
    m_search_input->SetForegroundColour(wxColour(43, 52, 54));
    m_search_input->SetFont(wxGetApp().bold_font());

    search_sizer->Add(new wxWindow(m_search_item, wxID_ANY, wxDefaultPosition, wxSize(0, 0)), 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(6));
    search_sizer->Add(m_search_input, 1, wxEXPAND | wxALL, FromDIP(2));
    //bbl for linux
    //search_sizer->Add(new wxWindow(m_search_input, wxID_ANY, wxDefaultPosition, wxSize(0, 0)), 0, wxEXPAND | wxLEFT, 16);


    m_search_item->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e) {
        m_search_input->SetFocus();
        });

    m_search_input->Bind(wxCUSTOMEVT_EXIT_SEARCH, [this](wxCommandEvent&) {
        Freeze();

        m_btn_search->Show();
        m_search_item->Hide();

        m_search_item->Refresh();
        m_search_item->Update();
        m_search_item->Layout();

        this->GetParent()->Refresh();
        this->GetParent()->Update();
        this->GetParent()->Layout();
        Thaw();
        });

    m_search_item->SetSizer(search_sizer);
    m_search_item->Layout();
    search_sizer->Fit(m_search_item);

    m_search_item->Hide();
    //m_btn_search->SetId(wxID_FIND_PROCESS);

    m_btn_search->Bind(
        wxEVT_LEFT_DOWN,
        [this](auto& e) {
            Freeze();
            if (m_presets_choice)
                m_presets_choice->Hide();

            m_btn_save_preset->Hide();
            m_btn_delete_preset->Hide(); // ORCA: fixes delete preset button visible while search box focused
            m_undo_btn->Hide();          // ORCA: fixes revert preset button visible while search box focused
            m_btn_search->Hide();
            m_search_item->Show();

            this->GetParent()->Refresh();
            this->GetParent()->Update();
            this->GetParent()->Layout();

            wxGetApp().plater()->search(false, m_type, m_top_panel->GetParent(), m_search_input, m_btn_search);
            Thaw();

        });

    m_undo_to_sys_btn->Bind(wxEVT_LEFT_DOWN, ([this](auto& e) { on_roll_back_value(true); }));
    /* m_search_btn->Bind(wxEVT_BUTTON, [](wxCommandEvent) { wxGetApp().plater()->search(false); });*/

    // Colors for ui "decoration"
    m_sys_label_clr = wxGetApp().get_label_clr_sys();
    m_modified_label_clr = wxGetApp().get_label_clr_modified();
    m_default_text_clr = wxGetApp().get_label_clr_default();

    m_main_sizer = new wxBoxSizer(wxVERTICAL);
    m_top_sizer = new wxBoxSizer(wxHORIZONTAL);


    // BBS: model config
    if (m_presets_choice) {
        m_presets_choice->Reparent(m_top_panel);
        //m_top_sizer->Add(m_presets_choice, 1, wxLEFT | wxRIGHT | wxALIGN_CENTER_VERTICAL, 1);
    }
    else {
        m_top_sizer->AddSpacer(10);
        m_top_sizer->AddStretchSpacer(1);
    }
    // new Layout

    create_preset_filters(_L("Printer"));

    //m_top_sizer->Add(m_undo_btn, 0, wxLEFT | wxALIGN_CENTER_VERTICAL, 5);
    // Not laid out in this tab either: hidden for the same reason.
    m_undo_btn->Hide();
    const float scale_factor = /*wxGetApp().*/em_unit(this) * 0.1;// GetContentScaleFactor();
#ifndef DISABLE_UNDO_SYS
    m_top_sizer->Add(m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_top_sizer->AddSpacer(8);
#else
    // Not laid out: hidden, or it stays at the panel's top-left corner, behind the preset combo.
    m_undo_to_sys_btn->Hide();
#endif
    //m_top_sizer->Add(m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    //m_top_sizer->Add(m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    m_btn_save_preset->Hide();
    m_btn_delete_preset->Hide();
    m_top_sizer->Add(m_btn_search, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    m_top_sizer->Add(m_search_item, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    //m_search_item->Show();
    m_top_sizer->AddStretchSpacer(8);

    // new Layout
    if (dynamic_cast<TabPrint*>(this) == nullptr) {
        m_static_title = new Label(m_top_panel, Label::Body_12, _L("Advance"));
        m_static_title->Wrap(-1);
        // BBS: open this tab by select first
        m_static_title->Bind(wxEVT_LEFT_UP, [this](auto& e) {
            restore_last_select_item();
            });
        m_top_sizer->Add(m_static_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
        m_mode_view = new SwitchButton(m_top_panel);
        //m_top_sizer->AddSpacer(4);
        m_top_sizer->Add(m_mode_view, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
    }

    //m_top_sizer->AddSpacer(10);

    m_top_sizer->SetMinSize(-1, 3 * m_em_unit);
    m_top_panel->SetSizer(m_top_sizer);
    //m_top_panel->SetBackgroundColour(wxColor(255, 0, 0));
    if (m_presets_choice)
        m_main_sizer->Add(m_top_panel, 0, wxEXPAND | wxUP | wxDOWN, m_em_unit);
    else
        m_top_panel->Hide();

    //m_top_panel->Hide();

#if 0
#ifdef _MSW_DARK_MODE
    // Sizer with buttons for mode changing
    if (wxGetApp().tabs_as_menu())
#endif
        m_mode_sizer = new ModeSizer(panel, int(0.5 * em_unit(this)));

    const float scale_factor = /*wxGetApp().*/em_unit(this) * 0.1;// GetContentScaleFactor();
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 0, wxEXPAND | wxBOTTOM, 3);
    m_hsizer->Add(m_presets_choice, 0, wxLEFT | wxRIGHT | wxTOP | wxALIGN_CENTER_VERTICAL, 3);
    m_hsizer->AddSpacer(int(4 * scale_factor));
    m_hsizer->Add(m_btn_save_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(4 * scale_factor));
    m_hsizer->Add(m_btn_delete_preset, 0, wxALIGN_CENTER_VERTICAL);
    if (m_btn_edit_ph_printer) {
        m_hsizer->AddSpacer(int(4 * scale_factor));
        m_hsizer->Add(m_btn_edit_ph_printer, 0, wxALIGN_CENTER_VERTICAL);
    }
    m_hsizer->AddSpacer(int(/*16*/8 * scale_factor));
    m_hsizer->Add(m_btn_hide_incompatible_presets, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8 * scale_factor));
    m_hsizer->Add(m_question_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_undo_to_sys_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->Add(m_undo_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(32 * scale_factor));
    m_hsizer->Add(m_search_btn, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(8 * scale_factor));
    m_hsizer->Add(m_btn_compare_preset, 0, wxALIGN_CENTER_VERTICAL);
    m_hsizer->AddSpacer(int(16 * scale_factor));
    // m_hsizer->AddStretchSpacer(32);
    // StretchSpacer has a strange behavior under OSX, so
    // There is used just additional sizer for m_mode_sizer with right alignment
    if (m_mode_sizer) {
        auto mode_sizer = new wxBoxSizer(wxVERTICAL);
        // Don't set the 2nd parameter to 1, making the sizer rubbery scalable in Y axis may lead
        // to wrong vertical size assigned to wxBitmapComboBoxes, see GH issue #7176.
        mode_sizer->Add(m_mode_sizer, 0, wxALIGN_RIGHT);
        m_hsizer->Add(mode_sizer, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, wxOSX ? 15 : 10);
    }

    //Horizontal sizer to hold the tree and the selected page.
    m_hsizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_hsizer, 1, wxEXPAND, 0);

    //left vertical sizer
    m_left_sizer = new wxBoxSizer(wxVERTICAL);
    m_hsizer->Add(m_left_sizer, 0, wxEXPAND | wxLEFT | wxTOP | wxBOTTOM, 3);
#endif
    // tree
    m_tabctrl = new TabCtrl(panel->GetParent(), wxID_ANY, wxDefaultPosition, wxSize(-1, -1),
        wxTR_NO_BUTTONS | wxTR_HIDE_ROOT | wxTR_SINGLE | wxTR_NO_LINES | wxBORDER_NONE | wxWANTS_CHARS | wxTR_FULL_ROW_HIGHLIGHT, true);
    m_tabctrl->Bind(wxEVT_RIGHT_DOWN, [this](auto& e) {}); // disable right select
    //m_tabctrl->SetBackgroundColor(wxColor(0, 255, 0));
    //m_left_sizer->Add(m_tabctrl, 1, wxEXPAND);
    const int img_sz = int(32 * scale_factor + 0.5f);
    m_icons = new wxImageList(img_sz, img_sz, false, 1);
    // Index of the last icon inserted into $self->{icons}.
    m_icon_count = -1;
    m_tabctrl->AssignImageList(m_icons);
    wxGetApp().UpdateDarkUI(m_tabctrl);

    // Delay processing of the following handler until the message queue is flushed.
    // This helps to process all the cursor key events on Windows in the tree control,
    // so that the cursor jumps to the last item.
    // BBS: bold selection
    m_tabctrl->Bind(wxEVT_TAB_SEL_CHANGING, [this](wxCommandEvent& event) {
        if (m_disable_tree_sel_changed_event)
            return;
        const auto sel_item = m_tabctrl->GetSelection();
        //OutputDebugStringA("wxEVT_TAB_SEL_CHANGING ");
        //OutputDebugStringA(m_title.c_str());
        //const auto selection = sel_item >= 0 ? m_tabctrl->GetItemText(sel_item) : "";
        //OutputDebugString(selection);
        //OutputDebugStringA("\n");
        m_tabctrl->SetItemBold(sel_item, false);
        });
    m_tabctrl->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& event) {
#ifdef __linux__
        // Events queue is opposite On Linux. wxEVT_SET_FOCUS invokes after wxEVT_TAB_SEL_CHANGED,
        // and a result wxEVT_KILL_FOCUS doesn't invoke for the TextCtrls.
        // So, call SetFocus explicitly for this control before changing of the selection.
        // Only when the focus is already in these settings: a page change that follows a selection in the
        // 3D scene must leave the keyboard there, or Delete and Ctrl+C/V go to this (often hidden) control.
        if (wxWindow* focus = wxWindow::FindFocus();
            focus != nullptr && (m_tabctrl->IsDescendant(focus) || (m_parent != nullptr && m_parent->IsDescendant(focus))))
            m_tabctrl->SetFocus();
#endif
        if (!m_disable_tree_sel_changed_event && !m_pages.empty()) {
            if (m_page_switch_running)
                m_page_switch_planned = true;
            else {
                m_page_switch_running = true;
                do {
                    m_page_switch_planned = false;
                    m_tabctrl->Update();
                } while (this->tree_sel_change_delayed(event));
                m_page_switch_running = false;
            }
        }
        });

    m_tabctrl->Bind(wxEVT_KEY_DOWN, &Tab::OnKeyDown, this);

    //m_main_sizer->Add(m_tabctrl, 1, wxEXPAND | wxALL, 0 );

    this->SetSizer(m_main_sizer);
    //this->Layout();
    m_page_view = m_parent->get_paged_view();

    // Initialize the page.
/*#ifdef __WXOSX__
    auto page_parent = m_tmp_panel;
#else
    auto page_parent = this;
#endif

    m_page_view = new wxScrolledWindow(page_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_page_sizer = new wxBoxSizer(wxVERTICAL);
    m_page_view->SetSizer(m_page_sizer);
    m_page_view->SetScrollbars(1, 20, 1, 2);
    m_hsizer->Add(m_page_view, 1, wxEXPAND | wxLEFT, 5);*/

    //m_btn_compare_preset->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) { compare_preset(); }));
    m_btn_save_preset->Bind(wxEVT_LEFT_DOWN, ([this](auto& e) { save_preset(); }));
    m_btn_delete_preset->Bind(wxEVT_LEFT_DOWN, ([this](auto& e) { delete_preset(); }));
    /*m_btn_hide_incompatible_presets->Bind(wxEVT_BUTTON, ([this](wxCommandEvent e) {
        toggle_show_hide_incompatible();
    }));

    if (m_btn_edit_ph_printer)
        m_btn_edit_ph_printer->Bind(wxEVT_BUTTON, [this](wxCommandEvent e) {
            if (m_preset_bundle->physical_printers.has_selection())
                m_presets_choice->edit_physical_printer();
            else
                m_presets_choice->add_physical_printer();
        });*/

        // Initialize the DynamicPrintConfig by default keys/values.
    build();

    // ys_FIXME: Following should not be needed, the function will be called later
    // (update_mode->update_visibility->rebuild_page_tree). This does not work, during the
    // second call of rebuild_page_tree m_tabctrl->GetFirstVisibleItem(); returns zero
    // for some unknown reason (and the page is not refreshed until user does a selection).
    rebuild_page_tree();

    m_completed = true;
}

void TabPrinter::updateVentorList(const std::unordered_set<wxString>& ventorList, const wxString& curPreset)
{
    m_wcb_choiceVendor->Clear();
    m_wcb_choiceVendor->Append(_L("ALL"));
    for (auto& ventor : ventorList)
    {
        m_wcb_choiceVendor->Append(ventor);
    }

    //m_wcb_choiceVendor->SetSelection(0);
    m_wcb_choiceVendor->SetStringSelection(curPreset);
}

void TabPrinter::updatePrintList(const std::unordered_set<wxString>& printerList, const wxString& curPreset)
{
    m_wcb_choicePrintType->Clear();
    m_wcb_choicePrintType->Append(_L("ALL"));
    for (auto& ventor : printerList)
    {
        m_wcb_choicePrintType->Append(ventor);
    }

    //m_wcb_choicePrintType->SetSelection(0);
    m_wcb_choicePrintType->SetStringSelection(curPreset);
}

static wxString process_nozzle_volume_label(NozzleVolumeType type)
{
    switch (type) {
    case nvtHighFlow:    return _L("High Flow");
    case nvtTPUHighFlow: return _L("TPU High Flow");
    case nvtHybrid:      return _L("Hybrid");
    case nvtStandard:
    default:             return _L("Standard");
    }
}

static NozzleVolumeType filament_nozzle_volume_type(NozzleVolumeType type)
{
    // Hybrid nozzles intentionally reuse the Standard parameter row in the
    // slicing configuration. Keep the UI/data lookup consistent with that
    // selection rule.
    return type == nvtHybrid ? nvtStandard : type;
}

static ExtruderType filament_extruder_type(const PresetBundle* bundle, size_t physical_extruder = 0)
{
    if (bundle != nullptr) {
        const auto* types = bundle->printers.get_edited_preset().config.option<ConfigOptionEnumsGeneric>("extruder_type");
        if (types != nullptr && !types->empty()) {
            if (types->size() != 1 && physical_extruder >= types->size())
                throw ConfigurationError("Incomplete filament drive type selection");
            const int value = types->get_at(physical_extruder);
            if (value >= int(etDirectDrive) && value <= int(etMaxExtruderType))
                return ExtruderType(value);
            throw ConfigurationError("Invalid filament drive type selection");
        }
    }
    return etDirectDrive;
}

static std::string nozzle_variant_parameter_key(const NozzleVariantInfo& variant)
{
    const long diameter_microns = std::lround(variant.nozzle_diameter * 1000.0);
    return std::to_string(diameter_microns) + ":" + std::to_string(int(variant.nozzle_volume_type));
}

static std::vector<ProcessVariantGroup> current_printer_motion_variant_groups(
    const DynamicPrintConfig& config, const PresetBundle& bundle, const std::vector<int>& config_indices)
{
    if (has_nozzle_type_parameters(config))
        return nozzle_type_ui_groups(config, NozzleParameterTable::Printer, bundle, config_indices);
    const size_t extruder_count = config_indices.size();
    std::vector<ProcessVariantGroup> groups;
    if (!printer_uses_motion_variant_fields(config))
        return groups;

    groups.reserve(extruder_count);
    for (size_t physical_extruder = 0; physical_extruder < extruder_count; ++physical_extruder) {
        NozzleVariantInfo selected = bundle.get_selected_nozzle_variant(physical_extruder);
        if (selected.variant_id.empty())
            continue;

        const ExtruderType drive = printer_physical_extruder_type(config, int(physical_extruder));
        const std::string key = nozzle_variant_parameter_key(selected);
        auto group = std::find_if(groups.begin(), groups.end(), [&key](const ProcessVariantGroup& candidate) {
            return candidate.key == key;
        });
        if (group == groups.end()) {
            groups.push_back({key, std::move(selected), {}, {}});
            group = std::prev(groups.end());
            group->drive = drive;
        }

        group->physical_extruder_ids.emplace_back(int(physical_extruder));
        group->config_indices.emplace_back(config_indices[physical_extruder]);
    }

    const bool mixed_drives = !groups.empty() && std::any_of(groups.begin(), groups.end(),
        [&](const ProcessVariantGroup& group) { return group.drive != groups.front().drive; });
    for (auto& group : groups)
        group.show_drive = mixed_drives;
    std::sort(groups.begin(), groups.end(), [](const ProcessVariantGroup& lhs, const ProcessVariantGroup& rhs) {
        if (std::abs(lhs.variant.nozzle_diameter - rhs.variant.nozzle_diameter) > EPSILON)
            return lhs.variant.nozzle_diameter < rhs.variant.nozzle_diameter;
        if (lhs.variant.nozzle_volume_type != rhs.variant.nozzle_volume_type)
            return lhs.variant.nozzle_volume_type < rhs.variant.nozzle_volume_type;
        return lhs.drive < rhs.drive;
    });
    return groups;
}

static std::vector<size_t> printer_motion_variant_group_source_indices(
    const DynamicPrintConfig& config, const ProcessVariantGroup& group, size_t option_size)
{
    const auto* extruder_variants = config.option<ConfigOptionStrings>("printer_extruder_variant");
    const auto* nozzle_variants = config.option<ConfigOptionInts>("printer_nozzle_variant");
    // Physical positions sharing the same nozzle identity form one product-level value.
    std::set<std::pair<std::string, int>> identities;
    if (extruder_variants != nullptr && nozzle_variants != nullptr) {
        for (int raw_index : group.config_indices) {
            if (raw_index >= 0 && size_t(raw_index) < extruder_variants->size() &&
                size_t(raw_index) < nozzle_variants->size()) {
                identities.emplace(extruder_variants->values[size_t(raw_index)],
                                   nozzle_variants->values[size_t(raw_index)]);
            }
        }
    }

    std::vector<size_t> result;
    const size_t selector_size = extruder_variants == nullptr || nozzle_variants == nullptr
        ? 0 : std::min(extruder_variants->size(), nozzle_variants->size());
    for (size_t index = 0; index < std::min(option_size, selector_size); ++index)
        if (identities.count({extruder_variants->values[index], nozzle_variants->values[index]}) != 0)
            result.emplace_back(index);
    if (result.empty()) {
        for (int raw_index : group.config_indices)
            if (raw_index >= 0 && size_t(raw_index) < option_size)
                result.emplace_back(size_t(raw_index));
    }
    sort_remove_duplicates(result);
    return result;
}

struct FilamentNozzleVariantGroup
{
    NozzleVariantInfo variant;
    ExtruderType extruder_type;
    std::vector<size_t> physical_nozzles;
};

static std::vector<FilamentNozzleVariantGroup> filament_nozzle_variants(const PresetBundle* bundle)
{
    if (bundle == nullptr || bundle->get_printer_extruder_count() < 1)
        return {};

    // Show the selected specifications once per drive type. Physical positions
    // remain available for compatibility checks, but do not own material values.
    const auto& printer_config = bundle->printers.get_edited_preset().config;
    std::vector<FilamentNozzleVariantGroup> groups;
    const int extruder_count = bundle->get_printer_extruder_count();
    for (int extruder_id = 0; extruder_id < extruder_count; ++extruder_id) {
        NozzleVariantInfo selected = bundle->get_selected_nozzle_variant(size_t(extruder_id));
        if (selected.variant_id.empty())
            continue;
        const ExtruderType drive = filament_extruder_type(bundle, size_t(extruder_id));
        selected.variant_index = filament_nozzle_variant_index(printer_config, size_t(extruder_id), selected.variant_index);
        const std::string key = nozzle_variant_parameter_key(selected);
        auto group = std::find_if(groups.begin(), groups.end(), [&](const FilamentNozzleVariantGroup& candidate) {
            return candidate.extruder_type == drive && nozzle_variant_parameter_key(candidate.variant) == key;
        });
        if (group == groups.end()) {
            groups.push_back({std::move(selected), drive, {}});
            group = std::prev(groups.end());
        }
        group->physical_nozzles.emplace_back(size_t(extruder_id));
    }

    std::sort(groups.begin(), groups.end(), [](const FilamentNozzleVariantGroup& lhs, const FilamentNozzleVariantGroup& rhs) {
        if (std::abs(lhs.variant.nozzle_diameter - rhs.variant.nozzle_diameter) > EPSILON)
            return lhs.variant.nozzle_diameter < rhs.variant.nozzle_diameter;
        if (lhs.variant.nozzle_volume_type != rhs.variant.nozzle_volume_type)
            return lhs.variant.nozzle_volume_type < rhs.variant.nozzle_volume_type;
        return lhs.extruder_type < rhs.extruder_type;
    });
    return groups;
}

static void prepare_shared_filament_variant_rows(DynamicPrintConfig& config)
{
    validate_filament_variant_table(config);
    const auto* variants = config.option<ConfigOptionStrings>("filament_extruder_variant");
    const auto* nozzles = config.option<ConfigOptionInts>("filament_nozzle_variant");
    if (variants == nullptr || variants->empty() || nozzles == nullptr || nozzles->size() != variants->size())
        throw ConfigurationError("Invalid filament nozzle selector arrays");

    // A common default may be expanded for editing, only over already declared
    // identities. Never invent a missing specification by copying another row.
    for (const std::string& key : filament_options_with_variant) {
        if (is_filament_variant_selector(key))
            continue;
        auto* values = dynamic_cast<ConfigOptionVectorBase*>(config.option(key, false));
        if (values == nullptr || values->size() != 1 || variants->size() == 1)
            continue;
        std::unique_ptr<ConfigOption> source(values->clone());
        values->resize(variants->size(), source.get());
    }
}

static wxString filament_nozzle_variant_label(const NozzleVariantInfo& variant)
{
    wxString diameter = wxString::Format("%.2f", variant.nozzle_diameter);
    while (diameter.EndsWith("0"))
        diameter.RemoveLast();
    if (diameter.EndsWith("."))
        diameter.RemoveLast();
    return wxString::Format("%s-%s", diameter, process_nozzle_volume_label(variant.nozzle_volume_type));
}

static void update_filament_variant_availability(FilamentVariantTabState& state,
                                                  const PresetBundle& bundle,
                                                  const DynamicPrintConfig& config,
                                                  const std::vector<FilamentNozzleVariantGroup>& groups)
{
    state.unavailable_reasons.clear();
    const FilamentCompatibilityMatrix compatibility = bundle.filament_compatibility_matrix(&config);
    if (compatibility.empty())
        return;

    for (size_t row = 0; row < std::min(state.layout.size(), groups.size()); ++row) {
        bool available = false;
        bool invalid = false;
        bool specification_forbidden = false;
        for (size_t nozzle : groups[row].physical_nozzles) {
            const auto* result = compatibility.result(0, nozzle);
            if (result != nullptr && result->can_use()) {
                // Every position in this group has the same drive and nozzle
                // specification. One usable position is enough to edit its values.
                available = true;
                break;
            }
            if (result == nullptr || result->status == FilamentCompatibilityStatus::InvalidConfiguration) {
                invalid = true;
                continue;
            }
            specification_forbidden |= std::any_of(result->diagnostics.begin(), result->diagnostics.end(),
                [](const FilamentCompatibilityDiagnostic& diagnostic) {
                    return diagnostic.reason == FilamentCompatibilityReason::NozzleVariantNotAllowed;
                });
        }
        if (!available) {
            state.unavailable_reasons[state.layout[row].first] = groups[row].physical_nozzles.empty() || invalid
                ? _L("Invalid filament compatibility configuration.")
                : specification_forbidden
                    ? _L("This nozzle specification is not supported.")
                    : _L("This filament cannot use any selected nozzle with this specification.");
        }
    }
}

void Tab::update_filament_nozzle_variant_switch(bool reload)
{
    if (auto* filament_tab = dynamic_cast<TabFilament*>(this))
        filament_tab->update_filament_nozzle_variant_switch_impl(reload);
}

void TabFilament::update_filament_nozzle_variant_switch_impl(bool reload)
{
    if (m_type != Preset::TYPE_FILAMENT || m_preset_bundle == nullptr ||
        m_presets == nullptr || m_config == nullptr)
        return;

    FilamentVariantTabState& state = filament_variant_state(this);
    state.layout.clear();
    state.unavailable_reasons.clear();
    try {
        if (has_nozzle_type_parameters(*m_config)) {
            const auto& printer = m_preset_bundle->printers.get_edited_preset().config;
            prepare_nozzle_parameter_table_for_editing(*m_config, NozzleParameterTable::Filament, &printer);
            const auto* types = m_config->option<ConfigOptionStrings>("filament_nozzle_types");
            for (size_t row = 0; row < types->size(); ++row)
                state.layout.emplace_back(int(row), from_u8(types->values[row]));
            state.configuration_error.clear();
        } else {
        const auto groups = filament_nozzle_variants(m_preset_bundle);
        const bool structured = m_preset_bundle->has_structured_nozzle_variants();
        if (!groups.empty()) {
            DynamicPrintConfig edited = *m_config;
            if (structured)
                prepare_shared_filament_variant_rows(edited);
            else {
                // Older printers select material values by drive/flow only.
                // A singleton nozzle selector is not a shared specification table.
                const auto* variants = edited.option<ConfigOptionStrings>("filament_extruder_variant");
                const size_t rows = variants == nullptr || variants->empty() ? 1 : variants->size();
                for (const std::string& key : filament_options_with_variant) {
                    if (is_filament_variant_selector(key))
                        continue;
                    auto* values = dynamic_cast<ConfigOptionVectorBase*>(edited.option(key, false));
                    if (values != nullptr && values->size() == 1 && rows > 1) {
                        std::unique_ptr<ConfigOption> source(values->clone());
                        values->resize(rows, source.get());
                    }
                }
            }
            const bool mixed_drives = std::any_of(groups.begin(), groups.end(), [&](const FilamentNozzleVariantGroup& group) {
                return group.extruder_type != groups.front().extruder_type;
            });
            for (const auto& group : groups) {
                const std::string extruder_variant = get_extruder_variant_string(group.extruder_type, group.variant.nozzle_volume_type);
                int source_index;
                if (structured) {
                    source_index = Slic3r::find_filament_variant_row(edited, extruder_variant, group.variant.variant_index);
                    if (source_index < 0)
                        throw ConfigurationError("Missing filament parameter row for " + extruder_variant +
                                                 ", specification " + std::to_string(group.variant.variant_index));
                } else {
                    source_index = edited.get_index_for_extruder(1, "", group.extruder_type,
                        group.variant.nozzle_volume_type, "filament_extruder_variant", 1);
                    if (source_index < 0 && group.variant.nozzle_volume_type != nvtStandard)
                        source_index = edited.get_index_for_extruder(1, "", group.extruder_type,
                            nvtStandard, "filament_extruder_variant", 1);
                    source_index = std::max(0, source_index);
                }
                wxString label = filament_nozzle_variant_label(group.variant);
                if (mixed_drives)
                    label = wxString::Format("%s / %s", nozzle_drive_label(group.extruder_type), label);
                state.layout.emplace_back(source_index, std::move(label));
            }
            // Apply default expansion only after the complete table and selection
            // have been checked, so opening an invalid preset cannot rewrite it.
            for (const std::string& key : filament_options_with_variant) {
                const ConfigOption* source = edited.option(key);
                ConfigOption* destination = m_config->option(key, false);
                if (source == nullptr || (destination != nullptr && *destination == *source))
                    continue;
                if (destination != nullptr && destination->type() == source->type())
                    destination->set(source);
                else
                    m_config->set_key_value(key, source->clone());
            }
        }
        state.configuration_error.clear();
        update_filament_variant_availability(state, *m_preset_bundle, *m_config, groups);
        }
    } catch (const ConfigurationError& error) {
        if (state.configuration_error != error.what())
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": " << error.what();
        state.configuration_error = error.what();
        state.layout = {{0, _L("Invalid filament nozzle parameter configuration.")}};
        state.unavailable_reasons[0] = _L("Invalid filament nozzle parameter configuration.");
    }

    // Layout and source rows remain available without a top-level variant selector.
    for (const PageShp& page : m_pages) {
        for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
            bool has_variant_field = false;
            for (const auto& entry : group->opt_map()) {
                if (auto* multi = dynamic_cast<MultiVariantField*>(group->get_field(entry.first))) {
                    multi->refresh_layout();
                    has_variant_field = true;
                }
            }
            if (has_variant_field && (!reload || page.get() != m_active_page))
                group->reload_config();
        }
    }
    if (reload) {
        reload_config();
        update_changed_ui();
        toggle_options();
    }
}

static void copy_process_variant_row(DynamicPrintConfig& destination_config, size_t destination_index,
                                     const DynamicPrintConfig& source_config, size_t source_index)
{
    for (const std::string& key : print_options_with_variant) {
        auto* destination = dynamic_cast<ConfigOptionVectorBase*>(destination_config.option(key, false));
        const auto* source = dynamic_cast<const ConfigOptionVectorBase*>(source_config.option(key));
        if (destination == nullptr || source == nullptr || source->empty())
            continue;

        std::unique_ptr<ConfigOption> source_copy(source->clone());
        const auto* source_vector = static_cast<const ConfigOptionVectorBase*>(source_copy.get());
        const size_t safe_source_index = std::min(source_index, source_vector->size() - 1);
        if (destination->size() <= destination_index)
            destination->resize(destination_index + 1, source_copy.get());
        destination->set_at(source_copy.get(), destination_index, safe_source_index);
    }
}

static int find_process_variant_row(const DynamicPrintConfig& config, int extruder_id,
                                    const std::string& extruder_variant, int nozzle_variant,
                                    bool require_extruder_id)
{
    const auto* ids = config.option<ConfigOptionInts>("print_extruder_id");
    const auto* variants = config.option<ConfigOptionStrings>("print_extruder_variant");
    const auto* nozzle_variants = config.option<ConfigOptionInts>("print_nozzle_variant");
    if (ids == nullptr || variants == nullptr || nozzle_variants == nullptr)
        return -1;

    const size_t row_count = std::min({ids->size(), variants->size(), nozzle_variants->size()});
    for (size_t index = 0; index < row_count; ++index) {
        if ((!require_extruder_id || ids->values[index] == extruder_id) &&
            variants->values[index] == extruder_variant &&
            nozzle_variants->values[index] == nozzle_variant)
            return int(index);
    }
    return -1;
}

static int find_process_extruder_row(const DynamicPrintConfig& config, int extruder_id,
                                     const std::string& extruder_variant)
{
    const auto* ids = config.option<ConfigOptionInts>("print_extruder_id");
    const auto* variants = config.option<ConfigOptionStrings>("print_extruder_variant");
    if (ids == nullptr || variants == nullptr)
        return -1;

    const size_t row_count = std::min(ids->size(), variants->size());
    for (size_t index = 0; index < row_count; ++index) {
        if (ids->values[index] == extruder_id && variants->values[index] == extruder_variant)
            return int(index);
    }
    return -1;
}

static std::vector<int> ensure_process_nozzle_variant_rows(
    DynamicPrintConfig& config, const PresetBundle* bundle, const DynamicPrintConfig* reference_config = nullptr)
{
    const int extruder_count = bundle == nullptr ? 0 : bundle->get_printer_extruder_count();
    std::vector<int> config_indices(size_t(std::max(0, extruder_count)), 0);
    if (extruder_count <= 0)
        return config_indices;

    if (has_nozzle_type_parameters(config)) {
        const auto& printer = bundle->printers.get_edited_preset().config;
        prepare_nozzle_parameter_table_for_editing(config, NozzleParameterTable::Process, &printer);
        for (int physical = 0; physical < extruder_count; ++physical) {
            const auto selected = bundle->get_selected_nozzle_variant(size_t(physical));
            config_indices[size_t(physical)] = find_nozzle_type_parameter_row(config, NozzleParameterTable::Process,
                printer_physical_extruder_type(printer, physical), selected.nozzle_volume_type);
        }
        return config_indices;
    }


    // Legacy diameter sibling presets are separate process profiles, not rows
    // in a nozzle-variant table. Use the same source row as slicing; creating
    // a row from the selected preset here would discard imported edits.
    if (!bundle->has_structured_nozzle_variants()) {
        const DynamicPrintConfig& printer_config = bundle->printers.get_edited_preset().config;
        if (!printer_config.has("extruder_variant_list"))
            return config_indices;
        std::vector<NozzleVolumeType> volume_types;
        for (int physical_extruder = 0; physical_extruder < extruder_count; ++physical_extruder)
            volume_types.push_back(bundle->get_selected_nozzle_variant(size_t(physical_extruder)).nozzle_volume_type);
        return config.select_extruder_variant_values(
            printer_config, volume_types, {}, "print_extruder_id", "print_extruder_variant",
            1, 0, bundle->get_selected_nozzle_variant_indices(), "print_nozzle_variant");
    }

    auto* ids = config.option<ConfigOptionInts>("print_extruder_id", true);
    auto* variants = config.option<ConfigOptionStrings>("print_extruder_variant", true);
    auto* nozzle_variants = config.option<ConfigOptionInts>("print_nozzle_variant", true);
    if (ids == nullptr || variants == nullptr || nozzle_variants == nullptr)
        return config_indices;

    if (ids->empty())
        ids->values.emplace_back(1);
    if (variants->empty())
        variants->values.emplace_back(get_extruder_variant_string(etDirectDrive, nvtStandard));
    if (nozzle_variants->empty())
        nozzle_variants->values.emplace_back(0);

    size_t row_count = std::max({ids->size(), variants->size(), nozzle_variants->size()});
    ids->values.resize(row_count, ids->values.front());
    variants->values.resize(row_count, variants->values.front());
    nozzle_variants->values.resize(row_count, nozzle_variants->values.front());

    const Preset& printer = bundle->printers.get_edited_preset();
    const auto* extruder_types = printer.config.option<ConfigOptionEnumsGeneric>("extruder_type");
    for (int physical_extruder = 0; physical_extruder < extruder_count; ++physical_extruder) {
        const NozzleVariantInfo selected = bundle->get_selected_nozzle_variant(size_t(physical_extruder));
        const ExtruderType extruder_type = extruder_types != nullptr &&
                physical_extruder < int(extruder_types->values.size())
            ? ExtruderType(extruder_types->values[size_t(physical_extruder)]) : etDirectDrive;
        const std::string wanted_variant = get_extruder_variant_string(
            extruder_type, filament_nozzle_volume_type(selected.nozzle_volume_type));
        const int wanted_id = physical_extruder + 1;

        int config_index = find_process_variant_row(
            config, wanted_id, wanted_variant, selected.variant_index, true);

        if (config_index < 0) {
            // A process variant is shared by all physical extruders using the
            // same nozzle diameter and flow type. Reuse that edited row first.
            const DynamicPrintConfig* source_config = &config;
            int source_index = find_process_variant_row(
                config, wanted_id, wanted_variant, selected.variant_index, false);

            // Compact 3MF files only contain rows for the currently selected
            // nozzles. Initialize an absent variant from the corresponding row
            // in the selected preset, never from another edited nozzle size.
            if (source_index < 0 && reference_config != nullptr) {
                source_index = find_process_variant_row(
                    *reference_config, wanted_id, wanted_variant, selected.variant_index, true);
                if (source_index < 0) {
                    source_index = find_process_variant_row(
                        *reference_config, wanted_id, wanted_variant, selected.variant_index, false);
                }
                if (source_index >= 0)
                    source_config = reference_config;
            }

            // Compatibility fallback for legacy presets without complete
            // variant metadata. Prefer an unmodified reference row.
            if (source_index < 0 && reference_config != nullptr) {
                source_index = find_process_extruder_row(*reference_config, wanted_id, wanted_variant);
                if (source_index < 0)
                    source_index = 0;
                source_config = reference_config;
            }
            if (source_index < 0) {
                source_index = find_process_extruder_row(config, wanted_id, wanted_variant);
                if (source_index < 0)
                    source_index = 0;
            }

            config_index = int(row_count++);
            copy_process_variant_row(config, size_t(config_index), *source_config, size_t(source_index));
            ids = config.option<ConfigOptionInts>("print_extruder_id", true);
            variants = config.option<ConfigOptionStrings>("print_extruder_variant", true);
            nozzle_variants = config.option<ConfigOptionInts>("print_nozzle_variant", true);
            ids->values.resize(row_count, wanted_id);
            variants->values.resize(row_count, wanted_variant);
            nozzle_variants->values.resize(row_count, selected.variant_index);
            ids->values[size_t(config_index)] = wanted_id;
            variants->values[size_t(config_index)] = wanted_variant;
            nozzle_variants->values[size_t(config_index)] = selected.variant_index;
        }
        config_indices[size_t(physical_extruder)] = config_index;
    }

    for (const std::string& key : print_options_with_variant) {
        auto* option = dynamic_cast<ConfigOptionVectorBase*>(config.option(key, false));
        if (option == nullptr || option->empty() || option->size() >= row_count)
            continue;
        std::unique_ptr<ConfigOption> source(option->clone());
        option->resize(row_count, source.get());
    }
    return config_indices;
}

static std::vector<ProcessVariantGroup> current_process_variant_groups(
    const PresetBundle* bundle, const std::vector<int>& config_indices)
{
    std::vector<ProcessVariantGroup> groups;
    if (bundle == nullptr)
        return groups;

    const auto& process = bundle->prints.get_edited_preset().config;
    if (has_nozzle_type_parameters(process))
        return nozzle_type_ui_groups(process, NozzleParameterTable::Process, *bundle, config_indices);

    const int extruder_count = bundle->get_printer_extruder_count();
    for (int physical_extruder = 0; physical_extruder < extruder_count; ++physical_extruder) {
        NozzleVariantInfo selected = bundle->get_selected_nozzle_variant(size_t(physical_extruder));
        if (selected.variant_id.empty())
            continue;
        const auto& config = bundle->printers.get_edited_preset().config;
        const ExtruderType drive = printer_physical_extruder_type(config, int(physical_extruder));
        const std::string key = nozzle_variant_parameter_key(selected);
        auto group = std::find_if(groups.begin(), groups.end(), [&key](const ProcessVariantGroup& candidate) {
            return candidate.key == key;
        });
        if (group == groups.end()) {
            groups.push_back({key, std::move(selected), {}, {}});
            group = std::prev(groups.end());
            group->drive = drive;
        }
        group->physical_extruder_ids.emplace_back(physical_extruder);
        group->config_indices.emplace_back(physical_extruder < int(config_indices.size())
            ? config_indices[size_t(physical_extruder)] : 0);
    }

    const bool mixed_drives = !groups.empty() && std::any_of(groups.begin(), groups.end(),
        [&](const ProcessVariantGroup& group) { return group.drive != groups.front().drive; });
    for (auto& group : groups)
        group.show_drive = mixed_drives;
    std::sort(groups.begin(), groups.end(), [](const ProcessVariantGroup& lhs, const ProcessVariantGroup& rhs) {
        if (std::abs(lhs.variant.nozzle_diameter - rhs.variant.nozzle_diameter) > EPSILON)
            return lhs.variant.nozzle_diameter < rhs.variant.nozzle_diameter;
        if (lhs.variant.nozzle_volume_type != rhs.variant.nozzle_volume_type)
            return lhs.variant.nozzle_volume_type < rhs.variant.nozzle_volume_type;
        return lhs.drive < rhs.drive;
    });
    return groups;
}

bool is_nozzle_type_auto_field(const std::string& opt_key)
{
    const auto* bundle = wxGetApp().preset_bundle;
    return bundle && is_multi_nozzle_auto_option(opt_key) &&
           is_multi_diameter_execution_candidate(bundle->printers.get_edited_preset().config, bundle->project_config);
}

wxString get_multi_variant_input_unavailable_reason(const std::string& opt_key, int opt_index)
{
    const std::string key = opt_key.substr(0, opt_key.find('#'));
    if (printer_options_with_variant_2.count(key) != 0 || printer_option_uses_nozzle_variant_row(key)) {
        const auto* printer_tab = dynamic_cast<TabPrinter*>(wxGetApp().get_tab(Preset::TYPE_PRINTER));
        if (printer_tab != nullptr && !printer_nozzle_variant_ui_state(printer_tab).configuration_error.empty())
            return _L("Invalid nozzle parameter configuration.");
        return {};
    }
    if (is_process_variant_option(key)) {
        const Tab* process_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
        if (process_tab != nullptr && !process_variant_state(process_tab).configuration_error.empty())
            return _L("Invalid nozzle parameter configuration.");
        return {};
    }
    if (!is_filament_variant_option(key))
        return {};
    const auto* tab = dynamic_cast<TabFilament*>(wxGetApp().get_tab(Preset::TYPE_FILAMENT));
    if (tab == nullptr)
        return {};
    const auto& reasons = filament_variant_state(tab).unavailable_reasons;
    const auto reason = reasons.find(opt_index);
    return reason == reasons.end() ? wxString() : reason->second;
}

std::vector<std::pair<int, wxString>> get_multi_variant_input_layout(const std::string& opt_key)
{
    std::vector<std::pair<int, wxString>> layout;
    if (is_filament_variant_option(opt_key)) {
        auto* tab = dynamic_cast<TabFilament*>(wxGetApp().get_tab(Preset::TYPE_FILAMENT));
        return tab == nullptr ? layout : filament_variant_state(tab).layout;
    }
    if (printer_options_with_variant_2.count(opt_key) != 0) {
        Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
        auto* printer_tab = dynamic_cast<TabPrinter*>(tab);
        if (printer_tab == nullptr)
            return layout;

        const PrinterNozzleVariantUiState& state = printer_nozzle_variant_ui_state(printer_tab);
        if (!state.configuration_error.empty())
            return {{0, _L("Invalid nozzle parameter configuration.")}};
        layout.reserve(state.motion_groups.size());
        for (const ProcessVariantGroup& group : state.motion_groups) {
            const int config_index = group.config_indices.empty() ? 0 : std::max(0, group.config_indices.front());
            const auto& config = printer_tab->get_presets()->get_edited_preset().config;
            if (has_nozzle_type_parameters(config)) {
                const size_t stride = nozzle_parameter_option_stride(config, NozzleParameterTable::Printer, opt_key);
                for (size_t mode = 0; mode < stride; ++mode) {
                    wxString label = shared_nozzle_group_label(group);
                    if (stride > 1)
                        label = wxString::Format("%s / %s", label, mode == 0 ? _L("Normal") : _L("Silent"));
                    layout.emplace_back(int(size_t(config_index) * stride + mode), std::move(label));
                }
            } else {
                layout.emplace_back(config_index, shared_nozzle_group_label(group));
            }
        }
        return layout;
    }

    Tab* process_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
    if (process_tab == nullptr)
        return layout;

    const auto& process = process_tab->get_presets()->get_edited_preset().config;
    if (has_nozzle_type_parameters(process) &&
        nozzle_type_parameter_storage(NozzleParameterTable::Process, opt_key) == NozzleTypeParameterStorage::Common)
        return {{0, wxEmptyString}};

    const ProcessVariantTabState& state = process_variant_state(process_tab);
    if (!state.configuration_error.empty())
        return {{0, _L("Invalid nozzle parameter configuration.")}};
    layout.reserve(state.groups.size());
    for (const ProcessVariantGroup& group : state.groups) {
        const int config_index = group.config_indices.empty() ? 0 : std::max(0, group.config_indices.front());
        layout.emplace_back(config_index, shared_nozzle_group_label(group));
    }
    return layout;
}

void Tab::update_process_extruder_switch(bool reload)
{
    const bool is_process_or_model = m_type == Preset::TYPE_PRINT || m_type == Preset::TYPE_MODEL;
    if (m_process_variant_switch == nullptr || !is_process_or_model ||
        m_preset_bundle == nullptr || m_config == nullptr)
        return;

    ProcessVariantTabState& state = process_variant_state(this);
    const std::string previous_key = m_process_variant_selection >= 0 &&
            m_process_variant_selection < int(state.groups.size())
        ? state.groups[size_t(m_process_variant_selection)].key : std::string();

    if (m_type == Preset::TYPE_PRINT) {
        if (m_presets == nullptr)
            return;
        try {
            DynamicPrintConfig reference_config = m_presets->get_selected_preset().config;
            if (!has_nozzle_type_parameters(*m_config))
                ensure_process_nozzle_variant_rows(reference_config, m_preset_bundle);
            const std::vector<int> config_indices = ensure_process_nozzle_variant_rows(
                m_presets->get_edited_preset().config, m_preset_bundle, &reference_config);
            state.groups = current_process_variant_groups(m_preset_bundle, config_indices);
            state.configuration_error.clear();
        } catch (const ConfigurationError& error) {
            if (state.configuration_error != error.what())
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": " << error.what();
            state.configuration_error = error.what();
            state.groups.clear();
        }
    } else {
        Tab* process_tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
        if (process_tab == nullptr || process_tab == this)
            return;
        process_tab->update_process_extruder_switch(false);
        state.groups = process_variant_state(process_tab).groups;
        state.configuration_error = process_variant_state(process_tab).configuration_error;
    }

    for (const PageShp& page : m_pages) {
        if (page.get() != m_active_page && is_sidebar_process_preset(*this, m_type))
            continue; // Hidden process fields refresh when their category is selected.
        for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
            bool has_variant_field = false;
            for (const auto& option_entry : group->opt_map()) {
                if (auto* multi_variant = dynamic_cast<MultiVariantField*>(
                        group->get_field(option_entry.first))) {
                    multi_variant->refresh_layout();
                    has_variant_field = true;
                }
            }
            if (has_variant_field && (!reload || page.get() != m_active_page))
                group->reload_config();
        }
    }

    std::vector<wxString> labels;
    labels.reserve(state.groups.size());
    for (const ProcessVariantGroup& group : state.groups)
        labels.emplace_back(shared_nozzle_group_label(group));
    m_process_variant_switch->SetOptions(labels);

    if (state.groups.empty()) {
        m_process_variant_selection = 0;
        update_process_extruder_switch_visibility();
        if (reload) {
            reload_config();
            update_changed_ui();
        }
        return;
    }

    int selection = -1;
    if (!previous_key.empty()) {
        const auto previous = std::find_if(state.groups.begin(), state.groups.end(), [&previous_key](const ProcessVariantGroup& group) {
            return group.key == previous_key;
        });
        if (previous != state.groups.end())
            selection = int(std::distance(state.groups.begin(), previous));
    }
    if (selection < 0) {
        const auto default_group = std::find_if(state.groups.begin(), state.groups.end(), [](const ProcessVariantGroup& group) {
            return group.variant.is_default;
        });
        selection = default_group == state.groups.end() ? 0 : int(std::distance(state.groups.begin(), default_group));
    }

    m_process_variant_switch->Enable(state.groups.size() > 1);
    select_process_extruder(selection, reload);
    update_process_extruder_switch_visibility();
}

void Tab::select_process_extruder(int selection, bool reload)
{
    if ((m_type != Preset::TYPE_PRINT && m_type != Preset::TYPE_MODEL) ||
        m_config == nullptr)
        return;

    ProcessVariantTabState& state = process_variant_state(this);
    if (state.groups.empty())
        return;
    selection = std::clamp(selection, 0, int(state.groups.size()) - 1);
    m_process_variant_selection = selection;
    if (m_process_variant_switch != nullptr)
        m_process_variant_switch->SetSelection(selection);

    if (reload) {
        reload_config();
        update_changed_ui();
        toggle_options();
        if (m_active_page != nullptr)
            m_active_page->update_visibility(m_mode, true);
        m_parent->Layout();
    }
}

bool Tab::sync_process_nozzle_variant_rows(const std::string& opt_key, int requested_source_index)
{
    if (m_type != Preset::TYPE_PRINT || m_config == nullptr || !is_process_variant_option(opt_key) ||
        has_nozzle_type_parameters(*m_config))
        return false;

    auto* option = dynamic_cast<ConfigOptionVectorBase*>(m_config->option(opt_key, false));
    if (option == nullptr || option->empty())
        return false;

    ProcessVariantTabState& state = process_variant_state(this);
    int group_index = m_process_variant_selection;
    if (requested_source_index >= 0) {
        group_index = -1;
        for (size_t index = 0; index < state.groups.size(); ++index) {
            const std::vector<size_t> indices = process_variant_group_source_indices(
                *m_config, state.groups[index], option->size());
            if (std::find(indices.begin(), indices.end(), size_t(requested_source_index)) != indices.end()) {
                group_index = int(index);
                break;
            }
        }
    }
    if (group_index < 0 || group_index >= int(state.groups.size()))
        return false;
    const ProcessVariantGroup& group = state.groups[size_t(group_index)];
    if (group.config_indices.empty())
        return false;

    const size_t source_index = requested_source_index >= 0 && size_t(requested_source_index) < option->size()
        ? size_t(requested_source_index) : size_t(group.config_indices.front()) < option->size()
        ? size_t(group.config_indices.front()) : 0;
    const std::vector<std::string> values_before_sync = option->vserialize();
    std::unique_ptr<ConfigOption> source(option->clone());
    bool changed = false;

    const std::vector<size_t> destination_indices =
        process_variant_group_source_indices(*m_config, group, option->size());

    for (size_t destination_index : destination_indices) {
        if (destination_index != source_index &&
            values_before_sync[destination_index] != values_before_sync[source_index]) {
            option->set_at(source.get(), destination_index, source_index);
            changed = true;
        }
    }
    return changed;
}

void Tab::update_process_extruder_switch_visibility()
{
    if (m_process_variant_sizer == nullptr || m_main_sizer == nullptr)
        return;

    if (!m_main_sizer->IsShown(m_process_variant_sizer))
        return;

    m_main_sizer->Show(m_process_variant_sizer, false);
    Layout();
    if (m_parent)
        m_parent->Layout();
}

bool Tab::validate_custom_gcodes()
{
    if (m_type != Preset::TYPE_FILAMENT &&
        (m_type != Preset::TYPE_PRINTER || static_cast<TabPrinter*>(this)->m_printer_technology != ptFFF))
        return true;
    if (m_active_page->title() != L("Custom G-code"))
        return true;

    // When we switch Settings tab after editing of the custom g-code, then warning message could ba already shown after KillFocus event
    // and then it's no need to show it again
    if (validate_custom_gcodes_was_shown) {
        validate_custom_gcodes_was_shown = false;
        return true;
    }

    bool valid = true;
    for (auto opt_group : m_active_page->m_optgroups) {
        assert(opt_group->opt_map().size() == 1);
        if (!opt_group->is_activated())
            break;
        std::string key = opt_group->opt_map().begin()->first;
        valid &= validate_custom_gcode(opt_group->title, boost::any_cast<std::string>(opt_group->get_value(key)));
        if (!valid)
            break;
    }
    return valid;
}

void Tab::set_just_edit(bool just_edit)
{
    m_just_edit = just_edit;
    if (just_edit) {
        m_presets_choice->Disable();
        m_btn_delete_preset->Disable();
    } else {
        m_presets_choice->Enable();
        m_btn_delete_preset->Enable();
    }
}

void Tab::compatible_widget_reload(PresetDependencies &deps)
{
    Field* field = this->get_field(deps.key_condition);
    if (!field)
        return;

    bool has_any = ! m_config->option<ConfigOptionStrings>(deps.key_list)->values.empty();
    has_any ? deps.btn->Enable() : deps.btn->Disable();
    deps.checkbox->SetValue(! has_any);

    field->toggle(! has_any);
}

void Tab::set_tooltips_text()
{
    // --- Tooltip text for reset buttons (for whole options group)
    // Text to be shown on the "Revert to system" aka "Lock to system" button next to each input field.
    //m_ttg_value_lock =		_(L("LOCKED LOCK icon indicates that the settings are the same as the system (or default) values "
    //                            "for the current option group"));
    //m_ttg_value_unlock =	_(L("UNLOCKED LOCK icon indicates that some settings were changed and are not equal "
    //                            "to the system (or default) values for the current option group.\n"
    //                            "Click to reset all settings for current option group to the system (or default) values."));
    //m_ttg_white_bullet_ns =	_(L("WHITE BULLET icon indicates a non system (or non default) preset."));
    //m_ttg_non_system =		&m_ttg_white_bullet_ns;
    // Text to be shown on the "Undo user changes" button next to each input field.
    //m_ttg_white_bullet =	_(L("WHITE BULLET icon indicates that the settings are the same as in the last saved "
    //                            "preset for the current option group."));
    //m_ttg_value_revert =	_(L("BACK ARROW icon indicates that the settings were changed and are not equal to "
    //                            "the last saved preset for the current option group.\n"
    //                            "Click to reset all settings for the current option group to the last saved preset."));

    
    m_tt_value_unlock =		_(L("Click to reset current value and attach to the global value."));
    // 	m_tt_white_bullet_ns=	_(L("WHITE BULLET icon indicates a non system preset."));
    //m_tt_non_system =		&m_ttg_white_bullet_ns;
    // Text to be shown on the "Undo user changes" button next to each input field.
    //m_tt_white_bullet =		_(L("WHITE BULLET icon indicates that the value is the same as in the last saved preset."));
    m_tt_value_revert =		_(L("Click to drop current modify and reset to saved value."));
}

//BBS: GUI refactor
Page::Page(wxWindow* parent, const wxString& title, int iconID, wxPanel* tab_owner) :
        m_tab_owner(tab_owner),
        m_parent(parent),
        m_title(title),
        m_iconID(iconID)
{
    m_vsizer = (wxBoxSizer*)parent->GetSizer();
    m_page_title = NULL;
    m_item_color = &wxGetApp().get_label_clr_default();
}

void Page::reload_config()
{
    for (auto group : m_optgroups)
        group->reload_config();
}

void Page::update_visibility(ConfigOptionMode mode, bool update_contolls_visibility)
{
    ParameterSwitchTrace trace("Page.visibility", this);
    bool ret_val = false;
    (void)mode;
    for (auto group : m_optgroups) {
        ret_val = (update_contolls_visibility     ?
                   group->update_visibility(mode) :  // update visibility for all controlls in group
                   group->is_visible(mode)           // just detect visibility for the group
                   ) || ret_val;
#if HIDE_FIRST_SPLIT_LINE
        // BBS: no line spliter for first group
        if (update_contolls_visibility && ret_val && first) {
            if (group->stb) group->stb->Hide();
            first = false;
        }
#endif
    }

    m_show = ret_val;
#ifdef __WXMSW__
    if (!m_show || !update_contolls_visibility) return;
    if (auto* scrolled_window = dynamic_cast<wxScrolledWindow*>(m_parent))
        scrolled_window->FitInside();
    m_parent->Layout();
    // BBS: fix field control position(
    trace.note("LAYOUT_QUEUED");
    wxTheApp->CallAfter([shared_this = shared_from_this(), diagnostic_origin = trace.id()]() {
        ParameterSwitchTrace callback_trace("Page.visibility.deferred_layout", shared_this.get());
        callback_trace.note("ORIGIN", " scheduled_by=", diagnostic_origin);
        for (auto group : shared_this->m_optgroups) {
            if (group->custom_ctrl) group->custom_ctrl->fixup_items_positions();
        }
    });
#endif
}

void Page::activate(ConfigOptionMode mode, std::function<void()> throw_if_canceled)
{
    ParameterSwitchTrace trace("Page.activate", this);
    if (ParameterSwitchTrace::enabled()) trace.note("STATE", " title=", into_u8(m_title), " groups=", m_optgroups.size());
#if 0 // BBS: page title
    if (m_page_title == NULL) {
        m_page_title = new Label(Label::Head_18, _(m_title), m_parent);
        m_vsizer->AddSpacer(30);
        m_vsizer->Add(m_page_title, 0, wxALIGN_CENTER);
        m_vsizer->AddSpacer(20);
    }
#else
    //m_vsizer->AddSpacer(10);
#endif
    (void)mode;
    bool created = false;
    for (const auto& group : m_optgroups) {
        trace.note("GROUP_ACTIVATE_BEGIN", " group=", group.get());
        if (group->activate(throw_if_canceled)) {
            attach_page_group(*this, *group);
            created = true;
        } else {
            auto* tab = static_cast<Tab*>(m_tab_owner);
            if (!is_sidebar_process_preset(*tab, tab->type()))
                continue;
            for (const auto& option : group->opt_map())
                if (auto* field = dynamic_cast<MultiVariantField*>(group->get_field(option.first)))
                    field->refresh_layout();
        }
        trace.note("GROUP_RELOAD_BEGIN", " group=", group.get());
        group->reload_config();
        trace.note("GROUP_RELOAD_END", " group=", group.get());
        throw_if_canceled();
    }
    // Tab::activate_selected_page() immediately follows with update_visibility(m_mode, true)
    // while m_page_view is frozen; avoid a duplicate visibility pass, deferred fixup, and child repaints.
    if (created)
        update_settings_panel_backgrounds(m_parent, false);
}

Page::~Page()
{
    ParameterSwitchTrace trace("Page.destruct", this);
    m_optgroups.clear();
}

void Page::clear()
{
    ParameterSwitchTrace trace("Page.clear", this);
    for (auto group : m_optgroups)
        group->clear();
    m_page_title = NULL;
}

void Page::msw_rescale()
{
    const bool process = in_process_parameter_list(m_parent);
    for (const auto& group : m_optgroups) {
        // wxMSW scales sizer borders when moving between monitors. The group
        // inset is in device pixels and is already included in the section gap.
        if (process && group->sizer) {
            if (auto* item = m_vsizer->GetItem(group->sizer))
                item->SetBorder(settings_process_group_inset_px);
        }
        group->msw_rescale();
    }
}

void Page::sys_color_changed()
{
    for (auto group : m_optgroups)
        group->sys_color_changed();
}

void Page::refresh()
{
    for (auto group : m_optgroups)
        group->refresh();
}

Field *Page::get_field(const t_config_option_key &opt_key, int opt_index /*= -1*/) const
{
    Field *field = nullptr;
    for (auto opt : m_optgroups) {
        field = opt->get_fieldc(opt_key, opt_index);
        if (field != nullptr) return field;
    }
    return field;
}

Line *Page::get_line(const t_config_option_key &opt_key)
{
    for (auto opt : m_optgroups)
        if (Line* line = opt->get_line(opt_key))
            return line;
    return nullptr;
}

bool Page::set_value(const t_config_option_key &opt_key, const boost::any &value)
{
    bool changed = false;
    for(auto optgroup: m_optgroups) {
        if (optgroup->set_value(opt_key, value))
            changed = true ;
    }
    return changed;
}

// package Slic3r::GUI::Tab::Page;
ConfigOptionsGroupShp Page::new_optgroup(const wxString &title, const wxString &icon, int noncommon_label_width /*= -1*/, bool is_extruder_og /* false */)
{
    //! config_ have to be "right"
    ConfigOptionsGroupShp optgroup  = is_extruder_og ? std::make_shared<ExtruderOptionsGroup>(m_parent, title, icon, m_config, true) // ORCA: add support for icons
        : std::make_shared<ConfigOptionsGroup>(m_parent, title, icon, m_config, true);
    optgroup->split_multi_line     = this->m_split_multi_line;
    optgroup->option_label_at_right = this->m_option_label_at_right;
    if (noncommon_label_width >= 0)
        optgroup->label_width = noncommon_label_width;

//BBS: GUI refactor
/*#ifdef __WXOSX__
    auto tab = parent()->GetParent()->GetParent();// GetParent()->GetParent();
#else
    auto tab = parent()->GetParent();// GetParent();
#endif*/
    auto tab = m_tab_owner;
    optgroup->set_config_category_and_type(m_title, static_cast<Tab*>(tab)->type());
    optgroup->m_on_change = [tab](t_config_option_key opt_key, boost::any value) {
        //! This function will be called from OptionGroup.
        //! Using of CallAfter is redundant.
        //! And in some cases it causes update() function to be recalled again
//!        wxTheApp->CallAfter([this, opt_key, value]() {
            static_cast<Tab*>(tab)->update_dirty();
            static_cast<Tab*>(tab)->on_value_change(opt_key, value);
//!        });
    };

    optgroup->m_get_initial_config = [tab]() {
        std::optional<Preset> storage;
        return static_cast<Tab*>(tab)->get_presets()->current_dirty_reference(storage).config;
    };

    optgroup->m_get_sys_config = [tab]() {
        DynamicPrintConfig config = static_cast<Tab*>(tab)->m_presets->get_selected_preset_parent()->config;
        return config;
    };

    optgroup->have_sys_config = [tab]() {
        return static_cast<Tab*>(tab)->m_presets->get_selected_preset_parent() != nullptr;
    };

    optgroup->rescale_extra_column_item = [](wxWindow* win) {
        auto *ctrl = dynamic_cast<wxStaticBitmap*>(win);
        if (ctrl == nullptr)
            return;

        ctrl->SetBitmap(reinterpret_cast<ScalableBitmap*>(ctrl->GetClientData())->bmp());
    };

    m_optgroups.push_back(optgroup);

    return optgroup;
}

const ConfigOptionsGroupShp Page::get_optgroup(const wxString& title) const
{
    for (ConfigOptionsGroupShp optgroup : m_optgroups) {
        if (optgroup->title == title)
            return optgroup;
    }

    return nullptr;
}

void TabSLAMaterial::build()
{
    //m_presets = &m_preset_bundle->sla_materials;
    //load_initial_data();

    //auto page = add_options_page(L("Material"), "");

    //auto optgroup = page->new_optgroup(L("Material"));
    //optgroup->append_single_option_line("material_colour");
    //optgroup->append_single_option_line("bottle_cost");
    //optgroup->append_single_option_line("bottle_volume");
    //optgroup->append_single_option_line("bottle_weight");
    //optgroup->append_single_option_line("material_density");

    //optgroup->m_on_change = [this, optgroup](t_config_option_key opt_key, boost::any value)
    //{
    //    if (opt_key == "material_colour") {
    //        update_dirty();
    //        on_value_change(opt_key, value);
    //        return;
    //    }

    //    DynamicPrintConfig new_conf = *m_config;

    //    if (opt_key == "bottle_volume") {
    //        double new_bottle_weight =  boost::any_cast<double>(value)*(new_conf.option("material_density")->getFloat() / 1000);
    //        new_conf.set_key_value("bottle_weight", new ConfigOptionFloat(new_bottle_weight));
    //    }
    //    if (opt_key == "bottle_weight") {
    //        double new_bottle_volume =  boost::any_cast<double>(value)/new_conf.option("material_density")->getFloat() * 1000;
    //        new_conf.set_key_value("bottle_volume", new ConfigOptionFloat(new_bottle_volume));
    //    }
    //    if (opt_key == "material_density") {
    //        double new_bottle_volume = new_conf.option("bottle_weight")->getFloat() / boost::any_cast<double>(value) * 1000;
    //        new_conf.set_key_value("bottle_volume", new ConfigOptionFloat(new_bottle_volume));
    //    }

    //    load_config(new_conf);

    //    update_dirty();

    //    // BBS
    //    // Change of any from those options influences for an update of "Sliced Info"
    //    //wxGetApp().sidebar().Layout();
    //};

    //optgroup = page->new_optgroup(L("Layers"));
    //optgroup->append_single_option_line("initial_layer_height");

    //optgroup = page->new_optgroup(L("Exposure"));
    //optgroup->append_single_option_line("exposure_time");
    //optgroup->append_single_option_line("initial_exposure_time");

    //optgroup = page->new_optgroup(L("Corrections"));
    //auto line = Line{ m_config->def()->get("material_correction")->full_label, "" };
    //for (auto& axis : { "X", "Y", "Z" }) {
    //    auto opt = optgroup->get_option(std::string("material_correction_") + char(std::tolower(axis[0])));
    //    opt.opt.label = axis;
    //    line.append_option(opt);
    //}

    //optgroup->append_line(line);

    //page = add_options_page(L("Dependencies"), "wrench.png");
    //optgroup = page->new_optgroup(L("Profile dependencies"));

    //create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
    //    return compatible_widget_create(parent, m_compatible_printers);
    //});
    //
    //Option option = optgroup->get_option("compatible_printers_condition");
    //option.opt.full_width = true;
    //optgroup->append_single_option_line(option);

    //create_line_with_widget(optgroup.get(), "compatible_prints", "", [this](wxWindow* parent) {
    //    return compatible_widget_create(parent, m_compatible_prints);
    //});

    //option = optgroup->get_option("compatible_prints_condition");
    //option.opt.full_width = true;
    //optgroup->append_single_option_line(option);

    //build_preset_description_line(optgroup.get());

    //page = add_options_page(L("Material printing profile"), "printer.png");
    //optgroup = page->new_optgroup(L("Material printing profile"));
    //option = optgroup->get_option("material_print_speed");
    //optgroup->append_single_option_line(option);
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabSLAMaterial::reload_config()
{
    this->compatible_widget_reload(m_compatible_printers);
    this->compatible_widget_reload(m_compatible_prints);
    Tab::reload_config();
}

void TabSLAMaterial::toggle_options()
{
    const Preset &current_printer = wxGetApp().preset_bundle->printers.get_edited_preset();
    std::string model = current_printer.config.opt_string("printer_model");
    m_config_manipulation.toggle_field("material_print_speed", model != "SL1");
    toggleByUserMode();
}

void TabSLAMaterial::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptFFF)
        return;

    update_description_lines();
    Layout();

// #ys_FIXME. Just a template for this function
//     m_update_cnt++;
//     ! something to update
//     m_update_cnt--;
//
//     if (m_update_cnt == 0)
        wxGetApp().mainframe->on_config_changed(m_config);
}

void TabSLAPrint::build()
{
    m_presets = &m_preset_bundle->sla_prints;
    load_initial_data();

//    auto page = add_options_page(L("Layers and perimeters"), "layers");
//
//    auto optgroup = page->new_optgroup(L("Layers"));
//    optgroup->append_single_option_line("layer_height");
//    optgroup->append_single_option_line("faded_layers");
//
//    page = add_options_page(L("Supports"), "support"/*"sla_supports"*/);
//    optgroup = page->new_optgroup(L("Supports"));
//    optgroup->append_single_option_line("supports_enable");
//
//    optgroup = page->new_optgroup(L("Support head"));
//    optgroup->append_single_option_line("support_head_front_diameter");
//    optgroup->append_single_option_line("support_head_penetration");
//    optgroup->append_single_option_line("support_head_width");
//
//    optgroup = page->new_optgroup(L("Support pillar"));
//    optgroup->append_single_option_line("support_pillar_diameter");
//    optgroup->append_single_option_line("support_small_pillar_diameter_percent");
//    optgroup->append_single_option_line("support_max_bridges_on_pillar");
//
//    optgroup->append_single_option_line("support_pillar_connection_mode");
//    optgroup->append_single_option_line("support_buildplate_only");
//    // TODO: This parameter is not used at the moment.
//    // optgroup->append_single_option_line("support_pillar_widening_factor");
//    optgroup->append_single_option_line("support_base_diameter");
//    optgroup->append_single_option_line("support_base_height");
//    optgroup->append_single_option_line("support_base_safety_distance");
//
//    // Mirrored parameter from Pad page for toggling elevation on the same page
//    optgroup->append_single_option_line("support_object_elevation");
//
//    Line line{ "", "" };
//    line.full_width = 1;
//    line.widget = [this](wxWindow* parent) {
//        return description_line_widget(parent, &m_support_object_elevation_description_line);
//    };
//    optgroup->append_line(line);
//
//    optgroup = page->new_optgroup(L("Connection of the support sticks and junctions"));
//    optgroup->append_single_option_line("support_critical_angle");
//    optgroup->append_single_option_line("support_max_bridge_length");
//    optgroup->append_single_option_line("support_max_pillar_link_distance");
//
//    optgroup = page->new_optgroup(L("Automatic generation"));
//    optgroup->append_single_option_line("support_points_density_relative");
//    optgroup->append_single_option_line("support_points_minimal_distance");
//
//    page = add_options_page(L("Pad"), "");
//    optgroup = page->new_optgroup(L("Pad"));
//    optgroup->append_single_option_line("pad_enable");
//    optgroup->append_single_option_line("pad_wall_thickness");
//    optgroup->append_single_option_line("pad_wall_height");
//    optgroup->append_single_option_line("pad_brim_size");
//    optgroup->append_single_option_line("pad_max_merge_distance");
//    // TODO: Disabling this parameter for the beta release
////    optgroup->append_single_option_line("pad_edge_radius");
//    optgroup->append_single_option_line("pad_wall_slope");
//
//    optgroup->append_single_option_line("pad_around_object");
//    optgroup->append_single_option_line("pad_around_object_everywhere");
//    optgroup->append_single_option_line("pad_object_gap");
//    optgroup->append_single_option_line("pad_object_connector_stride");
//    optgroup->append_single_option_line("pad_object_connector_width");
//    optgroup->append_single_option_line("pad_object_connector_penetration");
//
//    page = add_options_page(L("Hollowing"), "hollowing");
//    optgroup = page->new_optgroup(L("Hollowing"));
//    optgroup->append_single_option_line("hollowing_enable");
//    optgroup->append_single_option_line("hollowing_min_thickness");
//    optgroup->append_single_option_line("hollowing_quality");
//    optgroup->append_single_option_line("hollowing_closing_distance");
//
//    page = add_options_page(L("Advanced"), "advanced");
//    optgroup = page->new_optgroup(L("Slicing"));
//    optgroup->append_single_option_line("slice_closing_radius");
//    optgroup->append_single_option_line("slicing_mode");
//
//    page = add_options_page(L("Output options"), "output+page_white");
//    optgroup = page->new_optgroup(L("Output file"));
//    Option option = optgroup->get_option("filename_format");
//    option.opt.full_width = true;
//    optgroup->append_single_option_line(option);
//
//    page = add_options_page(L("Dependencies"), "advanced");
//    optgroup = page->new_optgroup(L("Profile dependencies"));
//
//    create_line_with_widget(optgroup.get(), "compatible_printers", "", [this](wxWindow* parent) {
//        return compatible_widget_create(parent, m_compatible_printers);
//    });
//
//    option = optgroup->get_option("compatible_printers_condition");
//    option.opt.full_width = true;
//    optgroup->append_single_option_line(option);
//
//    build_preset_description_line(optgroup.get());
}

// Reload current config (aka presets->edited_preset->config) into the UI fields.
void TabSLAPrint::reload_config()
{
    this->compatible_widget_reload(m_compatible_printers);
    Tab::reload_config();
}

void TabSLAPrint::update_description_lines()
{
    Tab::update_description_lines();

    //if (m_active_page && m_active_page->title() == "Supports")
    //{
    //    bool is_visible = m_config->def()->get("support_object_elevation")->mode <= m_mode;
    //    if (m_support_object_elevation_description_line)
    //    {
    //        m_support_object_elevation_description_line->Show(is_visible);
    //        if (is_visible)
    //        {
    //            bool elev = !m_config->opt_bool("pad_enable") || !m_config->opt_bool("pad_around_object");
    //            m_support_object_elevation_description_line->SetText(elev ? "" :
    //                from_u8((boost::format(_u8L("\"%1%\" is disabled because \"%2%\" is on in \"%3%\" category.\n"
    //                    "To enable \"%1%\", please switch off \"%2%\""))
    //                    % _L("Object elevation") % _L("Pad around object") % _L("Pad")).str()));
    //        }
    //    }
    //}
}

void TabSLAPrint::toggle_options()
{
    if (m_active_page)
        m_config_manipulation.toggle_print_sla_options(m_config);

    toggleByUserMode();
}

void TabSLAPrint::update()
{
    if (m_preset_bundle->printers.get_selected_preset().printer_technology() == ptFFF)
        return;

    m_update_cnt++;

    m_config_manipulation.update_print_sla_config(m_config, true);

    update_description_lines();
    //BBS: GUI refactor
    //Layout();
    m_parent->Layout();

    m_update_cnt--;

    if (m_update_cnt == 0) {
        toggle_options();

        // update() could be called during undo/redo execution
        // Update of objectList can cause a crash in this case (because m_objects doesn't match ObjectList)
        if (!wxGetApp().plater()->inside_snapshot_capture())
            wxGetApp().obj_list()->update_and_show_object_settings_item();

        wxGetApp().mainframe->on_config_changed(m_config);
    }
}

void TabSLAPrint::clear_pages()
{
    Tab::clear_pages();

    m_support_object_elevation_description_line = nullptr;
}

ConfigManipulation Tab::get_config_manipulation()
{
    auto load_config = [this]()
    {
        update_dirty();
        // Initialize UI components with the config values.
        reload_config();
        update();
    };

    auto cb_toggle_field = [this](const t_config_option_key& opt_key, bool toggle, int opt_index) {
        return toggle_option(opt_key, toggle, opt_index);
    };

    auto cb_toggle_line = [this](const t_config_option_key& opt_key, bool toggle) {
        return toggle_line(opt_key, toggle);
    };

    auto cb_value_change = [this](const std::string& opt_key, const boost::any& value) {
        return on_value_change(opt_key, value);
    };

    return ConfigManipulation(load_config, cb_toggle_field, cb_toggle_line, cb_value_change, nullptr, this);
}

void Tab::select_item(int item)
{
	int num = m_tabctrl->GetCount();
    if(item < num)
        m_tabctrl->SelectItem(item);
}

void Tab::select_item(wxString item)
{
    int index = 0;
	for (int i = 0; i < m_pages.size(); i++)
	{
        if (!m_pages[i]->get_show()) {
            index++;
            continue;
        }


		wxString txt = m_pages[i]->title();
		if(txt == item)
        {
            m_last_select_item = m_tabctrl->SelectItemByTitle(translate_category(txt, m_type));
            //m_last_select_item = index;
            break;
        }

        index++;
	}		
}

bool Tab::get_page_is_modified_values(wxString item)
{
    for (int i = 0; i < m_pages.size(); i++) {
        if (!m_pages[i]->get_show())
            continue;

        wxString txt = m_pages[i]->title();
        if (txt == item) {
            return m_pages[i]->m_is_modified_values;
        }
    }

    return false;
}
// BBS: fix scroll to tip view
class TabbarPresetScrolledWindow : public wxScrolledWindow
{
public:
    TabbarPresetScrolledWindow(wxWindow* parent)
        : wxScrolledWindow(parent,
            wxID_ANY,
            wxDefaultPosition,
            wxDefaultSize,
            wxVSCROLL) // hide hori-bar will cause hidden field mis-position
    {
        // ShowScrollBar(GetHandle(), SB_BOTH, FALSE);
        Bind(wxEVT_SCROLL_CHANGED, [this](auto& e) {
            wxWindow* child = dynamic_cast<wxWindow*>(e.GetEventObject());
            if (child != this)
                EnsureVisible(child);
            });
    }
    virtual bool ShouldScrollToChildOnFocus(wxWindow* child)
    {
        EnsureVisible(child);
        return false;
    }
    void EnsureVisible(wxWindow* win)
    {
        const wxRect viewRect(m_targetWindow->GetClientRect());
        const wxRect winRect(m_targetWindow->ScreenToClient(win->GetScreenPosition()), win->GetSize());
        if (viewRect.Contains(winRect)) {
            return;
        }
        if (winRect.GetWidth() > viewRect.GetWidth() || winRect.GetHeight() > viewRect.GetHeight()) {
            return;
        }
        int stepx, stepy;
        GetScrollPixelsPerUnit(&stepx, &stepy);

        int startx, starty;
        GetViewStart(&startx, &starty);
        // first in vertical direction:
        if (stepy > 0) {
            int diff = 0;

            if (winRect.GetTop() < 0) {
                diff = winRect.GetTop();
            }
            else if (winRect.GetBottom() > viewRect.GetHeight()) {
                diff = winRect.GetBottom() - viewRect.GetHeight() + 1;
                // round up to next scroll step if we can't get exact position,
                // so that the window is fully visible:
                diff += stepy - 1;
            }
            starty = (starty * stepy + diff) / stepy;
        }
        // then horizontal:
        if (stepx > 0) {
            int diff = 0;
            if (winRect.GetLeft() < 0) {
                diff = winRect.GetLeft();
            }
            else if (winRect.GetRight() > viewRect.GetWidth()) {
                diff = winRect.GetRight() - viewRect.GetWidth() + 1;
                // round up to next scroll step if we can't get exact position,
                // so that the window is fully visible:
                diff += stepx - 1;
            }
            startx = (startx * stepx + diff) / stepx;
        }
        Scroll(startx, starty);
    }
};

TabbarPresetCombox::TabbarPresetCombox(wxWindow* parent, const wxSize& size)
    : ::ComboBox(parent,
        wxID_ANY,
        wxEmptyString,
        wxDefaultPosition,
        size,
        0,
        nullptr,
        wxCB_READONLY,
        wxPU_CONTAINS_CONTROLS)
{
}

TabbarPresetCombox::~TabbarPresetCombox()
{
}

void TabbarPresetCombox::Clear()
{
    DoClear();
}

void* TabbarPresetCombox::GetClientData(unsigned int n) const
{
    return DoGetItemClientData(n);
}

HTabbarPrinter::HTabbarPrinter(ParamsPanel* parent, Preset::Type preset_type, PresetBundle* preset_bundle)
    : m_parent(parent), m_preset_bundle(preset_bundle)
{
    m_printer_collection = &preset_bundle->printers;
    m_filament_collection = &preset_bundle->filaments;

    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_TOP | wxTAB_TRAVERSAL/*, name*/);
    this->SetFont(Slic3r::GUI::wxGetApp().normal_font());

    wxGetApp().UpdateDarkUI(this);
    SetBackgroundColour(*wxWHITE);

    m_machine_sizer = new wxBoxSizer(wxVERTICAL);
    {
        Label* label_machine_type = new Label(this, _L("Printer: "), LB_PROPAGATE_MOUSE_EVENT);
        m_label_machine_type = new Label(this, _L("Printer"), LB_PROPAGATE_MOUSE_EVENT);
        wxBoxSizer* type_sizer = new wxBoxSizer(wxHORIZONTAL);
        type_sizer->Add(label_machine_type, 0, wxALIGN_CENTER);
        type_sizer->Add(m_label_machine_type, 0, wxALIGN_CENTER);
        m_machine_sizer->Add(type_sizer, 0, wxALIGN_LEFT);
        m_machine_sizer->AddSpacer(4);

        Label* label_machine_name = new Label(this, _L("Name: "), LB_PROPAGATE_MOUSE_EVENT);
        m_label_machine_name = new Label(this, _L("Name"), LB_PROPAGATE_MOUSE_EVENT);
        wxBoxSizer* name_sizer = new wxBoxSizer(wxHORIZONTAL);
        name_sizer->Add(label_machine_name, 0, wxALIGN_CENTER);
        name_sizer->Add(m_label_machine_name, 0, wxALIGN_CENTER);
        m_machine_sizer->Add(name_sizer, 0, wxALIGN_LEFT);
    }

    m_vendor_model_sizer = new wxBoxSizer(wxHORIZONTAL);
    {
        Label* label_vendor = new Label(this, _L("Vendor"), LB_PROPAGATE_MOUSE_EVENT);
        m_vendor_choice = new TabbarPresetCombox(this);
        m_vendor_model_sizer->Add(label_vendor, 0, wxALIGN_CENTER);
        m_vendor_model_sizer->AddSpacer(4);
        m_vendor_model_sizer->Add(m_vendor_choice, 1, wxLEFT | wxRIGHT | wxALIGN_CENTER_VERTICAL, 1);
        m_vendor_model_sizer->AddSpacer(10);

        Label* label_model = new Label(this, _L("Model"), LB_PROPAGATE_MOUSE_EVENT);
        m_model_choice = new TabbarPresetCombox(this);
        m_vendor_model_sizer->Add(label_model, 0, wxALIGN_CENTER);
        m_vendor_model_sizer->AddSpacer(4);
        m_vendor_model_sizer->Add(m_model_choice, 1, wxLEFT | wxRIGHT | wxALIGN_CENTER_VERTICAL, 1);
    }
    

    // search button
    m_search_button = new ScalableButton(this, wxID_ANY, "search", wxEmptyString, wxDefaultSize, wxDefaultPosition, wxBU_EXACTFIT | wxNO_BORDER, true);
    m_search_button->SetBackgroundColour(this->GetBackgroundColour());
    m_search_button->SetBitmapHovered_("search_hover");
    m_search_button->SetToolTip(_L("Search in preset"));
    // search box
    m_search_box = new StaticBox(this);
    StateColor box_colour(std::pair<wxColour, int>(*wxWHITE, StateColor::Normal));
    StateColor box_border_colour(std::pair<wxColour, int>(wxColour(238, 238, 238), StateColor::Normal));
    m_search_box->SetBackgroundColor(box_colour);
    m_search_box->SetBorderColor(box_border_colour);
    m_search_box->SetCornerRadius(5);
    // search input
    m_search_text_input = new TextInput(m_search_box, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxDefaultSize, 0 | wxBORDER_NONE);
    m_search_text_input->SetBackgroundColour(wxColour(238, 238, 238));
    m_search_text_input->SetForegroundColour(wxColour(43, 52, 54));
    m_search_text_input->SetFont(wxGetApp().bold_font());

    auto search_sizer = new wxBoxSizer(wxHORIZONTAL);
    search_sizer->Add(new wxWindow(m_search_box, wxID_ANY, wxDefaultPosition, wxSize(0, 0)), 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(6));
    search_sizer->Add(m_search_text_input, 1, wxEXPAND | wxALL, FromDIP(2));

    m_search_box->SetSizer(search_sizer);
    m_search_box->Layout();
    search_sizer->Fit(m_search_box);
    m_search_box->Hide();

    // mode view
    m_mode_title = new Label(this, Label::Body_12, _L("Advance"));
    m_mode_title->Wrap(-1);
    // BBS: open this tab by select first
    m_mode_title->Bind(wxEVT_LEFT_UP, [this](auto&)
        {
            Tab* tab = dynamic_cast<Tab*>(m_parent->get_current_tab());
            tab->restore_last_select_item();
        });

    m_mode_view = new SwitchButton(this, wxID_ABOUT);

    wxBoxSizer* sizer = new wxBoxSizer(wxHORIZONTAL);

    sizer->AddSpacer(10);
    sizer->Add(m_machine_sizer, 0, wxALIGN_CENTER);
    sizer->Add(m_vendor_model_sizer, 1, wxALIGN_CENTER);
    sizer->AddSpacer(10);

    sizer->Add(m_search_button, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    sizer->Add(m_search_box, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    sizer->AddSpacer(4);

    sizer->Add(m_mode_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 8);
    sizer->AddSpacer(4);
    sizer->Add(m_mode_view, 0, wxALIGN_CENTER_VERTICAL);
    sizer->AddSpacer(10);

    SetSizer(sizer);

    m_vendor_choice->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e)
        {
            void* vendor_data = m_vendor_choice->GetClientData(m_vendor_choice->GetSelection());
            std::string* vendor = static_cast<std::string*>(vendor_data);
            if (vendor)
            {
                m_parent->OnSelectPrinterVendor(*vendor);
            }
            else
            {
                void* model_data = m_model_choice->GetClientData(m_model_choice->GetSelection());
                ProfileModel* model = static_cast<ProfileModel*>(model_data);
                if (model)
                {
                    m_parent->OnSelectPrinterWildVendor();
                }
                else
                {
                    m_parent->OnSelectPrinterWildVendorModel();
                }
            }
        });

    m_model_choice->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e)
        {
            void* model_data = m_model_choice->GetClientData(m_model_choice->GetSelection());
            ProfileModel* model = static_cast<ProfileModel*>(model_data);
            if (model)
            {
                m_parent->OnSelectPrinterVendorModel(model->vendor, model->model);
            }
            else
            {
                void* vendor_data = m_vendor_choice->GetClientData(m_vendor_choice->GetSelection());
                std::string* vendor = static_cast<std::string*>(vendor_data);
                if (vendor)
                {
                    m_parent->OnSelectPrinterWildModel(*vendor);
                }
                else
                {
                    m_parent->OnSelectPrinterWildVendorModel();
                }
            }
        });

    m_search_box->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent& e)
        {
            m_search_text_input->SetFocus();
        });

    m_search_text_input->Bind(wxCUSTOMEVT_EXIT_SEARCH, [this](wxCommandEvent&) 
        {
        Freeze();

        m_search_button->Show();
        m_search_box->Hide();

        m_search_box->Refresh();
        m_search_box->Update();
        m_search_box->Layout();

        this->GetParent()->Refresh();
        this->GetParent()->Update();
        this->GetParent()->Layout();
        Thaw();
        });


    m_search_button->Bind(wxEVT_BUTTON,[this](wxCommandEvent&) 
        {
            Freeze();

            m_search_button->Hide();
            m_search_box->Show();

            this->GetParent()->Refresh();
            this->GetParent()->Update();
            this->GetParent()->Layout();

            Tab* tab = dynamic_cast<Tab*>(m_parent->get_current_tab());

            wxGetApp().plater()->search(false, tab->type(), this->GetParent(), m_search_text_input, m_search_button);
            Thaw();
        });
}

static std::string Loc_GetModel(const Preset& preset)
{
    return preset.config.opt_string("printer_model");
}

static std::string Loc_GetVendor(const Preset& preset)
{
    if (preset.vendor)
        return preset.vendor->name;

    std::string name = preset.config.opt_string("inherits");
    const std::map<std::string, ProfilePrinter*>& profile_printers = wxGetApp().app_config->get_profile_printers();
    auto iter = profile_printers.find(name);
    if (iter == profile_printers.end())
        return std::string();

    ProfilePrinter* printer = iter->second;
    return printer->vendor;
}

void HTabbarPrinter::ShowPrinter(bool show)
{
    m_vendor_model_sizer->Show(show);
}

void HTabbarPrinter::ShowFilament(bool show)
{
    m_machine_sizer->Show(show);
}

void HTabbarPrinter::SetMahineType(const wxString& type)
{
    m_label_machine_type->SetLabel(type);
}

void HTabbarPrinter::SetMahineName(const wxString& name)
{
    m_label_machine_name->SetLabel(name);
}

void HTabbarPrinter::OnUpdateVendor(const std::map<std::string, ProfileMachine>& machines, const std::string& vendor)
{
    m_vendor_choice->Clear();

    for (auto& iter : machines)
    {
        const std::string* name = &iter.first;
        int index = m_vendor_choice->Append(*name, wxNullBitmap, const_cast<std::string*>(name));
        if (*name != vendor)
            continue;
        m_vendor_choice->Select(index);
    }
    {
        m_vendor_choice->Append(_L("All"), wxNullBitmap, nullptr);
    }
}

void HTabbarPrinter::OnUpdateModel(const std::vector<const ProfileMachine*> machines, const std::string& model)
{
    m_model_choice->Clear();

    for (auto& machine : machines)
    {
        if (!machine)
            continue;

        for (auto& profile_model : machine->models)
        {
            int index = m_model_choice->Append(profile_model.model, wxNullBitmap, const_cast<ProfileModel*>(&profile_model));
            if (!model.empty() && profile_model.model != model)
                continue;
            m_model_choice->Select(index);
        }
    }
    {
        int index = m_model_choice->Append(_L("All"), wxNullBitmap, nullptr);
        if(model.empty())
            m_model_choice->Select(index);
    }

    SwitchButton* mode_view = dynamic_cast<Tab*>(m_parent->get_current_tab())->m_mode_view;
    m_mode_view->SetValue(mode_view->GetValue());
}

class DataViewTextRenderer : public wxDataViewCustomRenderer
{
public:
    DataViewTextRenderer(std::function<void()> func)
        : wxDataViewCustomRenderer(GetDefaultType(), wxDATAVIEW_CELL_ACTIVATABLE), m_func(func)
    {
    }

    bool SetValue(const wxVariant& value) override
    {
        m_value = value.GetString();
        return true;
    }

    bool GetValue(wxVariant& value) const override
    {

        value = m_value;
        return true;
    }

    bool Render(wxRect rect, wxDC* dc, int state) override
    {
        RenderText(m_value, 0, rect, dc, state & wxDATAVIEW_CELL_SELECTED ? 0 : state);
        return true;
    }

    virtual wxSize GetSize() const override
    {
        return GetTextExtent(m_value);
    }

    bool LeftClick(wxPoint cursor, wxRect cell, wxDataViewModel* model, const wxDataViewItem& item, unsigned int col) override
    {

        //m_func();
        return true;
    }

private:
    std::function<void()> m_func;
    wxString m_value;
};

TabbarDataViewModel::~TabbarDataViewModel()
{

}

unsigned int TabbarDataViewModel::GetColumnCount() const
{
    return 2;
}

wxString TabbarDataViewModel::GetColumnType(unsigned int col) const
{
    if (col == 0)
    {
        return wxT("string");
    }
    else
    {
        return wxDataViewTextRenderer::GetDefaultType();
    }
   
}

wxString TabbarDataViewModel::GetText(const wxDataViewItem& item) const
{
    if (!item.IsOk())
        return wxString();

    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    return node->text;
}

std::string TabbarDataViewModel::GetName(const wxDataViewItem& item) const
{
    if (!item.IsOk())
        return std::string();

    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    return node->name;
}

void TabbarDataViewModel::GetValue(wxVariant& variant, const wxDataViewItem& item, unsigned int col) const
{
    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    if (col == 0)
    {
        variant = node->text;
    }
    else if (col == 1)
    {
        if (node->parent != 0)
        {
            variant = wxString("...");
        }
    }
}

bool TabbarDataViewModel::SetValue(const wxVariant& variant, const wxDataViewItem& item, unsigned int col)
{
    if (col == 0)
    {
        TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
        node->text = variant.GetString();
    }
    else
    {
        int a = 0;
    }

    return true;
}

wxDataViewItem TabbarDataViewModel::GetParent(const wxDataViewItem& item) const
{
    if (!item.IsOk())
        return wxDataViewItem(nullptr);

    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    return wxDataViewItem(const_cast<TabbarDataViewModelNode*>(node->parent));
}

bool TabbarDataViewModel::IsContainer(const wxDataViewItem& item) const
{
    if (!item.IsOk())
        return true;

    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    return node->is_container;
}

unsigned int TabbarDataViewModel::GetChildren(const wxDataViewItem& item, wxDataViewItemArray& children) const
{
    if (!item.IsOk())
    {
        for (auto& root : m_roots)
        {
            children.Add(wxDataViewItem((void*)&m_nodes.at(root)));
        }
        return m_roots.size();
    }

    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    for (TabbarDataViewModelNode* child : node->children)
    {
        children.Add(wxDataViewItem(const_cast<TabbarDataViewModelNode*>(child)));
    }

    return node->children.size();
}

wxDataViewItem TabbarDataViewModel::AddRoot(const wxString& name)
{
    return _AddChild(0, name, name.ToStdString());
}

wxDataViewItem TabbarDataViewModel::AddChild(const wxDataViewItem& parent, const wxString& child, const std::string& name)
{
    if (!parent.IsOk())
    {
        return AddRoot(child);
    }

    TabbarDataViewModelNode* parent_node = static_cast<TabbarDataViewModelNode*>(parent.GetID());
    return _AddChild(parent_node->index, child, name);
}

wxDataViewItem TabbarDataViewModel::_AddChild(int parent, const wxString& child, const std::string& name)
{
    if (parent == 0 || m_nodes.count(parent) > 0)
    {
        std::pair<wxDataViewItem, wxDataViewItem> nodes = _CreateNode(parent, child, name);
        bool error = ItemAdded(nodes.first, nodes.second);
        return nodes.second;
    }
    else
    {
        assert(0);
        return wxDataViewItem(nullptr);
    }
}

std::pair<wxDataViewItem, wxDataViewItem> TabbarDataViewModel::_CreateNode(int parent, const wxString& child, const std::string& name)
{
    int index = m_next_index++;
    m_nodes[index].index = index;
    m_nodes[index].available = false;
    m_nodes[index].text = child;
    m_nodes[index].name = name;
    if (parent == 0)
    {
        m_nodes[index].parent = nullptr;
        m_nodes[index].is_container = true;
        m_roots.emplace_back(index);
        return std::pair<wxDataViewItem, wxDataViewItem>(wxDataViewItem(nullptr), wxDataViewItem(&m_nodes.at(index)));
    }
    else
    {
        m_nodes[index].parent = &m_nodes.at(parent);
        m_nodes[index].is_container = false;
        m_nodes.at(parent).is_container = true;
        m_nodes.at(parent).children.emplace_back(&m_nodes[index]);
        return std::pair<wxDataViewItem, wxDataViewItem>(wxDataViewItem(&m_nodes.at(parent)), wxDataViewItem(&m_nodes.at(index)));
    }
}

void TabbarDataViewModel::DeleteChildren(const wxDataViewItem& parent)
{
    if (!parent.IsOk())
    {
        assert(0);
    }
    else
    {
        TabbarDataViewModelNode* parent_node = static_cast<TabbarDataViewModelNode*>(parent.GetID());
        std::deque<TabbarDataViewModelNode*> nodes_with_children;
        std::vector<TabbarDataViewModelNode*> nodes_to_delete;
        if (parent_node->children.size() > 0)
        {
            nodes_with_children.emplace_back(parent_node);
        }
        while (nodes_with_children.size() > 0)
        {
            TabbarDataViewModelNode* node = nodes_with_children.front();
            nodes_to_delete.emplace_back(node);
            nodes_with_children.pop_front();
            for (auto child : node->children)
            {
                if (child->children.empty())
                    continue;
                nodes_with_children.emplace_back(child);
            }
        }
        for (int i = 0; i < nodes_to_delete.size(); ++i)
        {
            TabbarDataViewModelNode* node = nodes_to_delete[nodes_to_delete.size() - 1 - i];
            wxDataViewItemArray children;
            for (auto child : node->children)
            {
                children.Add(wxDataViewItem(child));
            }
            ItemsDeleted(wxDataViewItem(node), children);
            for (auto child : node->children)
            {
                m_nodes.erase(child->index);
            }
        }
        parent_node->children.clear();
    }
}

void TabbarDataViewModel::SetAvailable(const wxDataViewItem& item)
{
    if (!item.IsOk())
        return;

    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    node->available = true;
}

bool TabbarDataViewModel::GetAttr(const wxDataViewItem& item, unsigned int col, wxDataViewItemAttr& attr) const
{
    if (!item.IsOk())
        return false;

    if (col != 0)
        return false;

    TabbarDataViewModelNode* node = static_cast<TabbarDataViewModelNode*>(item.GetID());
    if (!node->available)
        return false;

    attr.SetBold(true);

    return true;
}


VTabbarPrinter::VTabbarPrinter(ParamsPanel* parent, Preset::Type preset_type, PresetBundle* preset_bundle)
    : m_parent(parent), m_preset_bundle(preset_bundle)
{
    {
        m_menu = new wxMenu;
        append_menu_item(m_menu, wxID_ANY, _L("Rename"), _L("Rename"),
            [this](wxCommandEvent&)
            {
                int a = 0;
            }, "", nullptr,
            [this]()
            {
                return true;
            }, this);

        append_menu_item(m_menu, wxID_ANY, _L("Delete"), _L("Delete"),
            [this](wxCommandEvent&)
            {
                int a = 0;
            }, "", nullptr,
            [this]()
            {
                return true;
            }, this);

    }

    m_printer_collection = &preset_bundle->printers;
    m_filament_collection = &preset_bundle->filaments;

    Create(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBK_LEFT | wxTAB_TRAVERSAL/*, name*/);
    this->SetFont(Slic3r::GUI::wxGetApp().normal_font());

    wxGetApp().UpdateDarkUI(this);
    SetBackgroundColour(*wxWHITE);

    wxBoxSizer* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->AddSpacer(10 * em_unit(this) / 10);
    {
        TabbarDataViewModel* model = new TabbarDataViewModel();
        m_priner_view = new wxDataViewCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxDV_NO_HEADER | wxBORDER_SIMPLE);
        m_priner_view->AssociateModel(model);

        wxDataViewTextRenderer* text_renderer = new wxDataViewTextRenderer();
        DataViewTextRenderer* more_renderer = new DataViewTextRenderer([this]()
            {
                this->PopupMenu(m_menu);
            });
        wxDataViewColumn* name_col = new wxDataViewColumn(_L("Name"), text_renderer, 0, wxCOL_WIDTH_AUTOSIZE);
        wxDataViewColumn* more_col = new wxDataViewColumn(_L("More"), more_renderer, 1, wxCOL_WIDTH_AUTOSIZE);
        bool err1 = m_priner_view->AppendColumn(name_col);
        bool err2 = m_priner_view->AppendColumn(more_col);

        m_printer_user_item = model->AddRoot(_L("User Printer Preset"));
        m_printer_system_item = model->AddRoot(_L("System Printer Preset"));

        m_priner_view->Bind(wxEVT_MOTION, [this](wxMouseEvent& event)
            {
                wxDataViewItem item;
                wxDataViewColumn* column = nullptr;
                m_priner_view->HitTest(event.GetPosition(), item, column);
                if (item.IsOk()) {
                    TabbarDataViewModel* model = dynamic_cast<TabbarDataViewModel*>(m_priner_view->GetModel());
                    if (model != nullptr)
                        m_priner_view->SetToolTip(model->GetText(item));
                }
                event.Skip();
            });
        sizer->Add(m_priner_view, 1, wxEXPAND);
        m_priner_view->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxCommandEvent& evt)
            {
                wxDataViewCtrl* vendor_view = dynamic_cast<wxDataViewCtrl*>(evt.GetEventObject());
                wxDataViewItem item = vendor_view->GetSelection();
                TabbarDataViewModel* model = dynamic_cast<TabbarDataViewModel*>(m_priner_view->GetModel());
//                int index = vendor_view->GetColumnIndex(vendor_view->GetCurrentColumn());
                m_parent->OnSelectName(model->GetName(item));
            });


        m_priner_view->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxDataViewEvent& evt)
            {
                int a = 0;
            });
    }

    sizer->AddSpacer(10 * em_unit(this) / 10);

    SetSizer(sizer);

    this->Layout();

    
}

void VTabbarPrinter::OnUpdateName(const std::set<std::string>& user_names, const std::set<std::string>& sys_names, const std::string& name,
                                  const std::unordered_set<std::string>& presets, const std::map<std::string, std::string>& display_names)
{
    _OnUpdateName(m_printer_user_item, user_names, name, presets, display_names);
    _OnUpdateName(m_printer_system_item, sys_names, name, presets, display_names);
}

void VTabbarPrinter::_OnUpdateName(wxDataViewItem root, const std::set<std::string>& names, const std::string& selected_name,
                                   const std::unordered_set<std::string>& presets, const std::map<std::string, std::string>& display_names)
{
    TabbarDataViewModel* model = dynamic_cast<TabbarDataViewModel*>(m_priner_view->GetModel());

    model->DeleteChildren(root);

    for (auto& name : names)
    {
        auto display_it = display_names.find(name);
        const std::string& display_name = display_it != display_names.end() ? display_it->second : name;
        wxDataViewItem item = model->AddChild(root, from_u8(display_name), name);
        if (selected_name == name)
        {
            m_priner_view->Select(item);
            m_priner_view->SetToolTip(from_u8(display_name));
        }

        if (presets.count(name) > 0)
        {
            model->SetAvailable(item);
        }
    }
    m_priner_view->Expand(root);
}

TabbarCtrlPrinter::TabbarCtrlPrinter(ParamsPanel* parent, HTabbarPrinter* h_tabbar, VTabbarPrinter* v_tabbar, PresetBundle* preset_bundle)
    : m_parent(parent), m_h_tabbar(h_tabbar), m_v_tabbar(v_tabbar)
{
    m_printer_collection = &preset_bundle->printers;
}

void TabbarCtrlPrinter::OnInit(Preset& preset)
{
    _SetPrimitivePreset(preset);
    _SetCurrentPreset(&preset);

    std::set<std::string> vendors;
    std::set<std::string> models;
    std::set<std::string> user_names;
    std::set<std::string> sys_names;
    const std::deque<Preset>& presets = m_printer_collection->get_presets();
    const std::map<std::string, ProfileMachine>&  profile_machines = wxGetApp().app_config->get_profile_machines();
    
    m_system_machines = &profile_machines;
    const ProfileMachine* machine = nullptr;

    std::string preset_vendor = Loc_GetVendor(preset);
    std::string preset_model = Loc_GetModel(preset);
    for (auto& iter : profile_machines)
    {
        const ProfileMachine& profile_machine = iter.second;

        vendors.emplace(profile_machine.vendor);
        
        if (profile_machine.vendor != preset_vendor)
            continue;

        machine = &profile_machine;

        for (auto& profile_model : profile_machine.models)
        {
            models.emplace(profile_model.model);

            if (profile_model.model != preset_model)
                continue;

            for (auto& profile_printer : profile_model.printers)
            {
                sys_names.emplace(profile_printer.name);
            }
        }
    }

    for (int i = presets.front().is_visible ? 0 : m_printer_collection->num_default_presets(); i < presets.size(); ++i)
    {
        if(!presets[i].is_visible || !presets[i].is_compatible)
            continue;

        if (presets[i].is_user())
        {
            std::string vendor = Loc_GetVendor(presets[i]);
            std::string model = Loc_GetModel(presets[i]);
            if (preset_vendor != vendor || preset_model != model)
                continue;

            user_names.emplace(presets[i].name);
        }

        m_presets.emplace(presets[i].name);
    }
    m_h_tabbar->ShowPrinter(true);
    m_h_tabbar->ShowFilament(false);
    m_h_tabbar->OnUpdateVendor(*m_system_machines, preset_vendor);
    m_h_tabbar->OnUpdateModel({ machine }, preset_model);
    m_v_tabbar->OnUpdateName(user_names, sys_names, preset.name, m_presets);
    m_parent->ShowDetialView(true);
    m_parent->ShowDeleteButton(preset.is_user());
    m_parent->Layout();

    m_h_tabbar->Hide();
    m_v_tabbar->Hide();
    m_parent->Layout();
}

void TabbarCtrlPrinter::OnExit()
{
    //std::string preset_name = _GetPrimitivePreset();
    //if (m_current_preset->name != preset_name)
    //{
    //    OnSelectName(preset_name);
    //}
}

void TabbarCtrlPrinter::OnSelectName(const wxString& name)
{
    Tab* tab = dynamic_cast<Tab*>(m_parent->get_current_tab());
    Preset* preset = tab->get_presets()->find_preset(name.ToStdString());
    if (!preset || !preset->is_visible || !preset->is_compatible)
    {
        m_parent->ShowDetialView(false);
        return;
    }

    m_parent->ShowDetialView(true);
    m_parent->ShowDeleteButton(preset->is_user());

    _ResetCurrentPreset();
    _SetCurrentPreset(preset);
    tab->select_preset(Preset::remove_suffix_modified(preset->name));
}

void TabbarCtrlPrinter::OnSelectWildVendorModel()
{
    std::set<std::string> user_names;
    std::set<std::string> sys_names;
    const std::deque<Preset>& presets = m_printer_collection->get_presets();

    for (auto& iter : *m_system_machines)
    {
        const ProfileMachine& profile_machine = iter.second;
        for (int i = 0; i < profile_machine.models.size(); ++i)
        {
            for (auto& profile_printer : profile_machine.models[i].printers)
            {
                assert(!profile_printer.name.empty());
                sys_names.emplace(profile_printer.name);
            }
        }
    }

    for (auto& preset : presets)
    {
        if (!preset.is_visible || !preset.is_compatible)
            continue;

        if (!preset.is_user())
            continue;

        user_names.emplace(preset.name);
    }

    std::vector<const ProfileMachine*> machines;
    for (auto& iter : *m_system_machines)
    {
        machines.emplace_back(&iter.second);
    }
    m_h_tabbar->OnUpdateModel(machines, std::string());
    m_v_tabbar->OnUpdateName(user_names, sys_names, *sys_names.begin(), m_presets);
    OnSelectName(*sys_names.begin());
}
void TabbarCtrlPrinter::OnSelectWildVendor()
{
    std::set<std::string> user_names;
    std::set<std::string> sys_names;
    const std::deque<Preset>& presets = m_printer_collection->get_presets();

    const ProfileMachine& profile_machine = m_system_machines->begin()->second;
    std::string vendor = profile_machine.vendor;
    std::string model;
    for (int i = 0; i < profile_machine.models.size(); ++i)
    {
        if (!model.empty())
            continue;

        for (auto& profile_printer : profile_machine.models[i].printers)
        {
            sys_names.emplace(profile_printer.name);
            if (sys_names.size() == 1)
            {
                model = profile_printer.model;
            }
        }
    }

    for (auto& preset : presets)
    {
        if (!preset.is_visible || !preset.is_compatible)
            continue;

        if (!preset.is_user())
            continue;

        std::string preset_vendor = Loc_GetVendor(preset);
        std::string preset_model = Loc_GetModel(preset);
        if (preset_model == model && preset_vendor == vendor)
        {
            user_names.emplace(preset.name);
        }
    }

    std::vector<const ProfileMachine*> machines;
    for (auto& iter : *m_system_machines)
    {
        machines.emplace_back(&iter.second);
    }
    m_h_tabbar->OnUpdateModel(machines, model);
    m_v_tabbar->OnUpdateName(user_names, sys_names, *sys_names.begin(), m_presets);
    OnSelectName(*sys_names.begin());
}
void TabbarCtrlPrinter::OnSelectWildModel(const wxString& vendor)
{
    std::set<std::string> user_names;
    std::set<std::string> sys_names;
    const std::deque<Preset>& presets = m_printer_collection->get_presets();

    const ProfileMachine& profile_machine = m_system_machines->at(vendor.ToStdString());
    for (auto& profile_model : profile_machine.models)
    {
        for (auto& profile_printer : profile_model.printers)
        {
            sys_names.emplace(profile_printer.name);
        }
    }

    for (auto& preset : presets)
    {
        if (!preset.is_visible || !preset.is_compatible)
            continue;

        if (!preset.is_user())
            continue;

        std::string preset_model = Loc_GetModel(preset);
        std::string preset_vendor = Loc_GetVendor(preset);
        if (preset_vendor == vendor)
        {
            user_names.emplace(preset.name);
        }
    }

    m_v_tabbar->OnUpdateName(user_names, sys_names, *sys_names.begin(), m_presets);
    OnSelectName(*sys_names.begin());
}

void TabbarCtrlPrinter::OnSelectVendor(const wxString& vendor)
{
    std::set<std::string> user_names;
    std::set<std::string> sys_names;
    const std::deque<Preset>& presets = m_printer_collection->get_presets();

    std::string model;
    const ProfileMachine& profile_machine = m_system_machines->at(vendor.ToStdString());
    for (int i = 0; i < profile_machine.models.size(); ++i)
    {
        if (!model.empty())
            continue;

        for (auto& profile_printer : profile_machine.models[i].printers)
        {
            sys_names.emplace(profile_printer.name);
            if (sys_names.size() == 1)
            {
                model = profile_printer.model;
            }
        }
    }

    for (auto& preset : presets)
    {
        if (!preset.is_visible || !preset.is_compatible)
            continue;

        if (!preset.is_user())
            continue;

        std::string preset_vendor = Loc_GetVendor(preset);
        std::string preset_model = Loc_GetModel(preset);
        if (preset_model == model && preset_vendor == vendor)
        {
            user_names.emplace(preset.name);
        }
    }

    m_h_tabbar->OnUpdateModel({ &profile_machine }, model);
    m_v_tabbar->OnUpdateName(user_names, sys_names, *sys_names.begin(), m_presets);
    OnSelectName(*sys_names.begin());
}

void TabbarCtrlPrinter::OnSelectVendorModel(const wxString& vendor, const wxString& model)
{
    std::set<std::string> user_names;
    std::set<std::string> sys_names;
    const std::deque<Preset>& presets = m_printer_collection->get_presets();

    const ProfileMachine& profile_machine = m_system_machines->at(vendor.ToStdString());
    for (auto& profile_model : profile_machine.models)
    {
        if (profile_model.model != model.ToStdString())
            continue;

        for (auto& profile_printer : profile_model.printers)
        {
            sys_names.emplace(profile_printer.name);
        }
    }

    for (auto& preset : presets)
    {
        if (!preset.is_visible || !preset.is_compatible)
            continue;

        if (!preset.is_user())
            continue;

        std::string preset_model = Loc_GetModel(preset);
        std::string preset_vendor = Loc_GetVendor(preset);
        if (preset_model == model && preset_vendor == vendor)
        {
            user_names.emplace(preset.name);
        }
    }

    m_v_tabbar->OnUpdateName(user_names, sys_names, *sys_names.begin(), m_presets);
    OnSelectName(*sys_names.begin());
}


void TabbarCtrlPrinter::_SetPrimitivePreset(const Preset& preset)
{
    m_primitive_preset_name = preset.name;
}

std::string TabbarCtrlPrinter::_GetPrimitivePreset() const
{
    return m_primitive_preset_name;
}

void TabbarCtrlPrinter::_SetCurrentPreset(Preset* preset)
{
    m_current_preset_visible = preset->is_visible;
    preset->is_visible = true;
    m_current_preset = preset;
}

void TabbarCtrlPrinter::_ResetCurrentPreset()
{
    if (!m_current_preset)
        return;

    m_current_preset->is_visible = m_current_preset_visible;
    m_current_preset = nullptr;
}

TabbarCtrlFilament::TabbarCtrlFilament(ParamsPanel* parent, HTabbarPrinter* h_tabbar, VTabbarPrinter* v_tabbar, PresetBundle* preset_bundle)
    : m_parent(parent), m_h_tabbar(h_tabbar), m_v_tabbar(v_tabbar)
{
    m_printer_collection = &preset_bundle->printers;
    m_filament_collection = &preset_bundle->filaments;
}

void TabbarCtrlFilament::OnInit(Preset& preset)
{
    _SetPrimitivePreset(preset);
    _SetCurrentPreset(&preset);

    Tab* tab_printer = dynamic_cast<Tab*>(m_parent->printer_panel());
    Preset& preset_printer = tab_printer->get_presets()->get_edited_preset();
    std::string vendor = Loc_GetVendor(preset_printer);
    std::string model = Loc_GetModel(preset_printer);
    //m_h_tabbar->OnUpdateVendor({ vendor }, vendor);
    //m_h_tabbar->OnUpdateModel({ model }, model);

    std::set<std::string> user_names;
    std::set<std::string> sys_names;
    std::map<std::string, std::string> filament_display_names;
    const std::deque<Preset>& presets = m_filament_collection->get_presets();
    for (size_t i = presets.front().is_visible ? 0 : m_filament_collection->num_default_presets(); i < presets.size(); ++i)
    {
        if (!presets[i].is_visible || !presets[i].is_compatible)
            continue;

        m_presets.emplace(presets[i].name);
        filament_display_names[presets[i].name] = MaterialListManager::instance().display_name_with_material_alias(presets[i]);

        if (presets[i].is_default || presets[i].is_system)
        {
            sys_names.emplace(presets[i].name);
        }
        else if (presets[i].is_user())
        {
            user_names.emplace(presets[i].name);
        }
    }

    m_h_tabbar->ShowPrinter(false);
    m_h_tabbar->ShowFilament(true);
    m_h_tabbar->SetMahineType(_L(model));
    m_h_tabbar->SetMahineName(_L(preset_printer.name));
    //m_h_tabbar->OnUpdateVendor({ vendor }, vendor);
    //m_h_tabbar->OnUpdateModel({ model }, model);
    m_v_tabbar->OnUpdateName(user_names, sys_names, preset.name, m_presets, filament_display_names);
    m_parent->ShowDetialView(true);
    m_parent->ShowDeleteButton(preset.is_user());
    m_parent->Layout();

    m_h_tabbar->Hide();
    m_v_tabbar->Hide();
    m_parent->Layout();
}

void TabbarCtrlFilament::OnExit()
{
    //std::string preset_name = _GetPrimitivePreset();
    //if (m_current_preset->name != preset_name)
    //{
    //    OnSelectName(preset_name);
    //}
}

void TabbarCtrlFilament::OnSelectVendor(const wxString& vendor)
{
    // nothing to do
}

void TabbarCtrlFilament::OnSelectModel(const wxString& model)
{
    // nothing to do
}

void TabbarCtrlFilament::OnSelectName(const wxString& name)
{
    Tab* tab = dynamic_cast<Tab*>(m_parent->get_current_tab());
    Preset* preset = tab->get_presets()->find_preset(name.ToStdString());
    if (!preset || !preset->is_visible || !preset->is_compatible)
        return;

    m_parent->ShowDetialView(true);
    m_parent->ShowDeleteButton(preset->is_user());

    _ResetCurrentPreset();
    _SetCurrentPreset(preset);
    tab->select_preset(Preset::remove_suffix_modified(preset->name));
}

void TabbarCtrlFilament::_SetPrimitivePreset(const Preset& preset)
{
    m_primitive_preset_name = preset.name;
}

std::string TabbarCtrlFilament::_GetPrimitivePreset() const
{
    return m_primitive_preset_name;
}

void TabbarCtrlFilament::_SetCurrentPreset(Preset* preset)
{
    m_current_preset_visible = preset->is_visible;
    preset->is_visible = true;
    m_current_preset = preset;
}

void TabbarCtrlFilament::_ResetCurrentPreset()
{
    if (!m_current_preset)
        return;

    m_current_preset->is_visible = m_current_preset_visible;
    m_current_preset = nullptr;
}

} // GUI
} // Slic3r
