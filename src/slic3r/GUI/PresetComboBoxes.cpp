#include "PresetComboBoxes.hpp"
#include "OfficialFilamentColorDialog.hpp"
#include "FilamentPanel.h"

#include <cstddef>
#include <vector>
#include <string>
#include <boost/algorithm/string.hpp>

#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/button.h>
#include <wx/statbox.h>
#include <wx/colordlg.h>
#include <wx/wupdlock.h>
#include <wx/menu.h>
#include <wx/odcombo.h>
#include <wx/listbook.h>

#ifdef _WIN32
#include <wx/msw/dcclient.h>
#include <wx/msw/private.h>
#endif

#include "libslic3r/libslic3r.h"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/NozzlePreset.hpp"
#include "libslic3r/MaterialListManager.hpp"
#include "libslic3r/Color.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "Plater.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "Tab.hpp"
#include "ConfigWizard.hpp"
#include "../Utils/ASCIIFolding.hpp"
#include "../Utils/FixModelByWin10.hpp"
#include "../Utils/UndoRedo.hpp"
#include "../Utils/ColorSpaceConvert.hpp"
#include "BitmapCache.hpp"
#include "SavePresetDialog.hpp"
#include "MsgDialog.hpp"
#include "slic3r/GUI/ParamsDialog.hpp"
#include "slic3r/GUI/CreatePresetsDialog.hpp"
#include "slic3r/GUI/CalibrationWizardCaliPage.hpp"

// A workaround for a set of issues related to text fitting into gtk widgets:
#if defined(__WXGTK20__) || defined(__WXGTK3__)
    #include <glib-2.0/glib-object.h>
    #include <pango-1.0/pango/pango-layout.h>
    #include <gtk/gtk.h>
#endif

using Slic3r::GUI::format_wxstr;

namespace Slic3r {
namespace GUI {

#define BORDER_W 10

// ---------------------------------
// ***  PresetComboBox  ***
// ---------------------------------

/* For PresetComboBox we use bitmaps that are created from images that are already scaled appropriately for Retina
 * (Contrary to the intuition, the `scale` argument for Bitmap's constructor doesn't mean
 * "please scale this to such and such" but rather
 * "the wxImage is already sized for backing scale such and such". )
 * Unfortunately, the constructor changes the size of wxBitmap too.
 * Thus We need to use unscaled size value for bitmaps that we use
 * to avoid scaled size of control items.
 * For this purpose control drawing methods and
 * control size calculation methods (virtual) are overridden.
 **/

PresetComboBox::PresetComboBox(wxWindow* parent, Preset::Type preset_type, const wxSize& size, PresetBundle* preset_bundle /* = nullptr*/)
    : ::ComboBox(parent,
                 wxID_ANY,
                 wxEmptyString,
                 wxDefaultPosition,
                 size,
                 0,
                 nullptr,
                 wxCB_READONLY,
                 Preset::Type::TYPE_FILAMENT == preset_type ? wxBORDER_NONE : wxPU_CONTAINS_CONTROLS)
    ,
    m_type(preset_type),
    m_last_selected(wxNOT_FOUND),
    m_em_unit(em_unit(this)),
    m_preset_bundle(preset_bundle ? preset_bundle : wxGetApp().preset_bundle)
{
#ifdef __WXMSW__
    if (preset_type == Preset::TYPE_FILAMENT)
        SetFont(Label::Body_13);
#endif // __WXMSW__

    switch (m_type)
    {
    case Preset::TYPE_PRINT: {
        m_collection = &m_preset_bundle->prints;
        m_main_bitmap_name = "cog";
        break;
    }
    case Preset::TYPE_FILAMENT: {
        m_collection = &m_preset_bundle->filaments;
        m_main_bitmap_name = "spool";
        break;
    }
    case Preset::TYPE_SLA_PRINT: {
        m_collection = &m_preset_bundle->sla_prints;
        m_main_bitmap_name = "cog";
        break;
    }
    case Preset::TYPE_SLA_MATERIAL: {
        m_collection = &m_preset_bundle->sla_materials;
        m_main_bitmap_name = "blank_16";
        break;
    }
    case Preset::TYPE_PRINTER: {
        m_collection = &m_preset_bundle->printers;
        m_main_bitmap_name = "printer";
        break;
    }
    default: break;
    }

    m_bitmapCompatible   = ScalableBitmap(this, "flag_green");
    m_bitmapIncompatible = ScalableBitmap(this, "flag_red");

    // parameters for an icon's drawing
    fill_width_height();

    Bind(wxEVT_MOUSEWHEEL, [this](wxMouseEvent& e) {
        if (m_suppress_change)
            e.StopPropagation();
        else
            e.Skip();
    });
    Bind(wxEVT_COMBOBOX_DROPDOWN, [this](wxCommandEvent&) { m_suppress_change = false; });
    Bind(wxEVT_COMBOBOX_CLOSEUP,  [this](wxCommandEvent&) { m_suppress_change = true;  });

    Bind(wxEVT_COMBOBOX, &PresetComboBox::OnSelect, this);
}

void PresetComboBox::OnSelect(wxCommandEvent& evt)
{
    // Under OSX: in case of use of a same names written in different case (like "ENDER" and "Ender")
    // m_presets_choice->GetSelection() will return first item, because search in PopupListCtrl is case-insensitive.
    // So, use GetSelection() from event parameter
    auto selected_item = evt.GetSelection();

    auto marker = reinterpret_cast<Marker>(this->GetClientData(selected_item));
    if (marker >= LABEL_ITEM_DISABLED && marker < LABEL_ITEM_MAX)
        this->SetSelection(m_last_selected);
    else if (on_selection_changed && (m_last_selected != selected_item || m_collection->current_is_dirty())) {
        m_last_selected = selected_item;
        on_selection_changed(selected_item);
        evt.StopPropagation();
    }
    evt.Skip();
}

PresetComboBox::~PresetComboBox()
{
}

BitmapCache& PresetComboBox::bitmap_cache()
{
    static BitmapCache bmps;
    return bmps;
}

void PresetComboBox::set_label_marker(int item, LabelItemType label_item_type)
{
    this->SetClientData(item, (void*)label_item_type);
}

bool PresetComboBox::set_printer_technology(PrinterTechnology pt)
{
    if (printer_technology != pt) {
        printer_technology = pt;
        return true;
    }
    return false;
}

void PresetComboBox::invalidate_selection()
{
    m_last_selected = INT_MAX; // this value means that no one item is selected
}

void PresetComboBox::validate_selection(bool predicate/*=false*/)
{
    if (predicate ||
        // just in case: mark m_last_selected as a first added element
        m_last_selected == INT_MAX)
        m_last_selected = GetCount() - 1;
}

void PresetComboBox::update_selection()
{
    /* If selected_preset_item is still equal to INT_MAX, it means that
     * there is no presets added to the list.
     * So, select last combobox item ("Add/Remove preset")
     */
    validate_selection();

    SetSelection(m_last_selected);
#ifdef __WXMSW__
    // From the Windows 2004 the tooltip for preset combobox doesn't work after next call of SetTooltip()
    // (There was an issue, when tooltip doesn't appears after changing of the preset selection)
    // But this workaround seems to work: We should to kill tooltip and than set new tooltip value
    SetToolTip(NULL);
#endif
    SetToolTip(GetString(m_last_selected));

// A workaround for a set of issues related to text fitting into gtk widgets:
#if defined(__WXGTK20__) || defined(__WXGTK3__)
    GList* cells = gtk_cell_layout_get_cells(GTK_CELL_LAYOUT(m_widget));

    // 'cells' contains the GtkCellRendererPixBuf for the icon,
    // 'cells->next' contains GtkCellRendererText for the text we need to ellipsize
    if (!cells || !cells->next) return;

    auto cell = static_cast<GtkCellRendererText *>(cells->next->data);

    if (!cell) return;

    g_object_set(G_OBJECT(cell), "ellipsize", PANGO_ELLIPSIZE_END, (char*)NULL);

    // Only the list of cells must be freed, the renderer isn't ours to free
    g_list_free(cells);
#endif
}

int PresetComboBox::update_ams_color()
{
    if (m_filament_idx < 0) return -1;
    int idx = selected_ams_filament();
    std::string color;
    if (idx < 0) {
        auto *preset = m_collection->find_preset(Preset::remove_suffix_modified(GetLabel().ToUTF8().data()));
        if (preset) color = preset->config.opt_string("default_filament_colour", 0u);
        if (color.empty()) return -1;
    } else {
        auto &ams_list = wxGetApp().preset_bundle->filament_ams_list;
        auto  iter     = ams_list.find(idx);
        if (iter == ams_list.end()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": ams %1% out of range %2%") % idx % ams_list.size();
            return -1;
        }
        color = iter->second.opt_string("filament_colour", 0u);
    }
    DynamicPrintConfig *cfg        = &wxGetApp().preset_bundle->project_config;
    auto colors = static_cast<ConfigOptionStrings*>(cfg->option("filament_colour")->clone());
    colors->values[m_filament_idx] = color;
    DynamicPrintConfig new_cfg;
    new_cfg.set_key_value("filament_colour", colors);
    cfg->apply(new_cfg);
    wxGetApp().plater()->on_config_change(new_cfg);
    //trigger the filament color changed
    wxCommandEvent *evt = new wxCommandEvent(EVT_FILAMENT_COLOR_CHANGED);
    evt->SetInt(m_filament_idx);
    wxQueueEvent(wxGetApp().plater(), evt);
    return idx;
}

wxColor PresetComboBox::different_color(wxColor const &clr)
{
    if (clr.GetLuminance() < 0.51) return *wxWHITE;
    return *wxBLACK;
}

// Keep the canonical preset name (including for compatibility and save-as).
wxString printer_settings_preset_label(const PresetBundle* bundle, const Preset& preset)
{
    if (bundle && preset.type == Preset::TYPE_PRINTER && preset.is_system &&
        preset.name == bundle->printers.get_selected_preset_name() &&
        multi_nozzle_diameter_mode_enabled(bundle->project_config) &&
        nozzle_preset_capabilities(preset.config).allows_mode(true)) {
        const std::string display = preset.config.opt_string("printer_model") + " Multiple nozzle";
        if (!bundle->printers.find_preset(display, false))
            return from_u8((preset.is_dirty ? Preset::suffix_modified() : std::string()) + display);
    }
    return from_u8(preset.label(true));
}

// Mode names are presentation only. Selection and dirty updates use the item-to-preset map.
static wxString process_preset_display_label(const PresetBundle* bundle, const Preset& preset, const wxString& label)
{
    if (bundle == nullptr || preset.type != Preset::TYPE_PRINT || !preset.is_system ||
        !has_nozzle_type_parameters(preset.config) ||
        !multi_nozzle_diameter_mode_enabled(bundle->project_config))
        return label;

    const Preset& printer = bundle->printers.get_edited_preset();
    if (!nozzle_preset_capabilities(printer.config).allows_mode(true))
        return label;

    const Preset* base = bundle->printers.get_preset_base(printer);
    const auto* compatible = preset.config.option<ConfigOptionStrings>("compatible_printers");
    if (base == nullptr || compatible == nullptr ||
        std::find(compatible->values.begin(), compatible->values.end(), base->name) == compatible->values.end())
        return label;

    // Keep sibling-diameter and user preset names intact, even when incompatible items are shown.
    const size_t machine_tail = preset.name.find('@');
    if (machine_tail == std::string::npos)
        return label;
    std::string quality = preset.name.substr(0, machine_tail);
    boost::algorithm::trim(quality);
    if (quality.empty())
        return label;
    return (preset.is_dirty ? from_u8(Preset::suffix_modified()) : wxString()) +
        "Multi-diameter " + from_u8(quality);
}

static bool should_warn_about_layer_height(const PresetBundle &bundle, const Preset &preset)
{
    // Resolve the plate's actual nozzles before checking merged physical layers.
    const auto &printer = bundle.printers.get_edited_preset().config;
    if (is_multi_diameter_execution_candidate(printer, bundle.project_config))
        return false;
    return !bundle.is_print_preset_compatible_with_nozzle_variants(preset);
}

static wxString append_preset_compatibility_error(wxString description, const Preset &preset)
{
    if (!preset.compatibility_error.empty()) {
        if (!description.empty())
            description += "\n";
        description += from_u8(preset.compatibility_error);
    }
    return description;
}

wxString PresetComboBox::get_tooltip(const Preset &preset)
{
    if (m_type == Preset::TYPE_FILAMENT && m_preset_bundle != nullptr) {
        const bool is_user_base_filament = preset.is_user() && preset.inherits().empty() &&
            (preset.file.find("filament/base") != std::string::npos || preset.file.find("filament\\base") != std::string::npos);
        if (is_user_base_filament)
            return append_preset_compatibility_error(from_u8(preset.label(true)), preset);

        return append_preset_compatibility_error(
            from_u8(MaterialListManager::instance().display_name_with_material_alias(preset, true)), preset);
    }

    wxString tooltip = process_preset_display_label(m_preset_bundle, preset, from_u8(preset.name));
    if (m_type == Preset::TYPE_PRINT && m_preset_bundle != nullptr &&
        m_preset_bundle->is_print_preset_compatible_with_nozzle_variants(preset, true) &&
        should_warn_about_layer_height(*m_preset_bundle, preset))
        tooltip += "\n" + _L("Outside recommended range") + "\n" +
                   _L("Usable, but printing quality may be affected.");
    // BBS: FIXME
#if 0
    if (m_type == Preset::TYPE_FILAMENT) {
        int temperature[4] = { 0,0,0,0 };
        if (preset.config.has("nozzle_temperature_initial_layer")) //get the nozzle_temperature_initial_layer
            temperature[0] = preset.config.opt_int("nozzle_temperature_initial_layer", 0);
        if (preset.config.has("nozzle_temperature")) //get the nozzle temperature
            temperature[1] = preset.config.opt_int("nozzle_temperature", 0);
        if (preset.config.has("bed_temperature_initial_layer")) //get the bed_temperature_initial_layer
            temperature[2] = preset.config.opt_int("bed_temperature_initial_layer", 0);
        if (preset.config.has("bed_temperature")) //get the bed_temperature
            temperature[3] = preset.config.opt_int("bed_temperature", 0);

        tooltip += wxString::Format("\nNozzle First Layer:%d, Other Layer:%d\n Bed First Layer:%d, Other Layers:%d",
            temperature[0], temperature[1], temperature[2], temperature[3]);
    }
#endif
    return append_preset_compatibility_error(tooltip, preset);
}

wxString PresetComboBox::get_preset_name(const Preset & preset)
{
    return from_u8(preset.name/* + suffix(preset)*/);
}

void PresetComboBox::update(std::string select_preset_name)
{
    Freeze();
    Clear();
    m_preset_names_by_item.clear();
    m_device_filaments_by_item.clear();
    m_first_ams_filament = m_last_ams_filament = 0;
    invalidate_selection();

    const std::deque<Preset>& presets = m_collection->get_presets();

    std::map<wxString, std::pair<wxBitmap*, bool>>  nonsys_presets;
    std::map<wxString, wxBitmap*>                   incomp_presets;

    wxString selected = "";
    if (!presets.front().is_visible)
        set_label_marker(Append(separator(L("System presets")), wxNullBitmap));

    for (size_t i = presets.front().is_visible ? 0 : m_collection->num_default_presets(); i < presets.size(); ++i)
    {
        const Preset& preset = presets[i];
        if (!m_show_all && (!preset.is_visible || !preset.is_compatible))
            continue;

        // marker used for disable incompatible printer models for the selected physical printer
        bool is_enabled = m_type == Preset::TYPE_PRINTER && printer_technology != ptAny ? preset.printer_technology() == printer_technology : true;
        if (select_preset_name.empty() && is_enabled)
            select_preset_name = preset.name;

        wxBitmap* bmp = get_bmp(preset);
        assert(bmp);

        if (!is_enabled)
            incomp_presets.emplace(get_preset_name(preset), bmp);
        else if (preset.is_default || preset.is_system)
        {
            Append(get_preset_name(preset), *bmp);
            validate_selection(preset.name == select_preset_name);
        }
        else
        {
            nonsys_presets.emplace(get_preset_name(preset), std::pair<wxBitmap*, bool>(bmp, is_enabled));
            if (preset.name == select_preset_name || (select_preset_name.empty() && is_enabled))
                selected = get_preset_name(preset);
        }
        if (i + 1 == m_collection->num_default_presets())
            set_label_marker(Append(separator(L("System presets")), wxNullBitmap));
    }
    if (!nonsys_presets.empty())
    {
        set_label_marker(Append(separator(L("User presets")), wxNullBitmap));
        for (std::map<wxString, std::pair<wxBitmap*, bool>>::iterator it = nonsys_presets.begin(); it != nonsys_presets.end(); ++it) {
            int item_id = Append(it->first, *it->second.first);
            bool is_enabled = it->second.second;
            if (!is_enabled)
                set_label_marker(item_id, LABEL_ITEM_DISABLED);
            validate_selection(it->first == selected);
        }
    }
    if (!incomp_presets.empty())
    {
        set_label_marker(Append(separator(L("Incompatible presets")), wxNullBitmap));
        for (std::map<wxString, wxBitmap*>::iterator it = incomp_presets.begin(); it != incomp_presets.end(); ++it) {
            set_label_marker(Append(it->first, *it->second), LABEL_ITEM_DISABLED);
        }
    }

    update_selection();
    Thaw();
}

void PresetComboBox::show_all(bool show_all)
{
    m_show_all = show_all;
    update();
}

void PresetComboBox::update()
{
    this->update(into_u8(this->GetString(this->GetSelection())));
}

void PresetComboBox::update_from_bundle()
{
    this->update(m_collection->get_selected_preset().name);
}

void PresetComboBox::add_ams_filaments(std::string selected, bool alias_name)
{
    bool is_bbl_vendor_preset = m_preset_bundle->is_bbl_vendor();
    if (is_bbl_vendor_preset && !m_preset_bundle->filament_ams_list.empty()) {
        set_label_marker(Append(separator(L("CFS filaments")), wxNullBitmap));
        m_first_ams_filament = GetCount();
        auto &filaments      = m_collection->get_presets();
        for (auto &entry : m_preset_bundle->filament_ams_list) {
            auto &      tray        = entry.second;
            std::string filament_id = tray.opt_string("filament_id", 0u);
            if (filament_id.empty()) continue;
            auto iter = std::find_if(filaments.begin(), filaments.end(),
                [&filament_id, this](auto &f) { return f.is_compatible && m_collection->get_preset_base(f) == &f && f.filament_id == filament_id; });
            if (iter == filaments.end()) {
                auto filament_type = tray.opt_string("filament_type", 0u);
                if (!filament_type.empty()) {
                    filament_type = "Generic " + filament_type;
                    iter          = std::find_if(filaments.begin(), filaments.end(),
                                        [&filament_type](auto &f) { return f.is_compatible && f.is_system && boost::algorithm::starts_with(f.name, filament_type); });
                }
            }
            if (iter == filaments.end()) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": filament_id %1% not found or system or compatible") % filament_id;
                continue;
            }
            const_cast<Preset&>(*iter).is_visible = true;
            auto color = tray.opt_string("filament_colour", 0u);
            auto name = tray.opt_string("tray_name", 0u);
            wxBitmap bmp(*get_extruder_color_icon(color, name, 24, 16));
            int item_id = Append(get_preset_name(*iter), bmp.ConvertToImage(), &m_first_ams_filament + entry.first);
            m_preset_names_by_item[item_id] = iter->name;
            //validate_selection(id->value == selected); // can not select
        }
        m_last_ams_filament = GetCount();
    }
}

int PresetComboBox::selected_ams_filament() const
{
    if (m_first_ams_filament && m_last_selected >= m_first_ams_filament && m_last_selected < m_last_ams_filament) {
        return reinterpret_cast<int *>(GetClientData(m_last_selected)) - &m_first_ams_filament;
    }
    return -1;
}

void PresetComboBox::msw_rescale()
{
    m_em_unit = em_unit(this);
    Rescale();

    m_bitmapIncompatible.msw_rescale();
    m_bitmapCompatible.msw_rescale();

    // parameters for an icon's drawing
    fill_width_height();

    // TYPE_INVALID combo boxes are used as standalone filters and have no
    // PresetCollection. Their items are managed by the owning tab, so only
    // refresh preset-backed combo boxes here.
    if (m_collection)
        update();
}

void PresetComboBox::sys_color_changed()
{
    wxGetApp().UpdateDarkUI(this);
    msw_rescale();
}

void PresetComboBox::fill_width_height()
{
    // To avoid asserts, each added bitmap to wxBitmapCombobox should be the same size, so
    // set a bitmap's height to m_bitmapCompatible->GetHeight() and norm_icon_width to m_bitmapCompatible->GetWidth()
    icon_height     = m_bitmapCompatible.GetBmpHeight();
    norm_icon_width = m_bitmapCompatible.GetBmpWidth();

    /* It's supposed that standard size of an icon is 16px*16px for 100% scaled display.
    * So set sizes for solid_colored icons used for filament preset
    * and scale them in respect to em_unit value
    */
    const float scale_f = (float)m_em_unit * 0.1f;

    thin_icon_width = lroundf(8 * scale_f);          // analogue to 8px;
    wide_icon_width = norm_icon_width + thin_icon_width;

    space_icon_width      = lroundf(2 * scale_f);
    thin_space_icon_width = lroundf(4 * scale_f);
    wide_space_icon_width = lroundf(6 * scale_f);
}

wxString PresetComboBox::separator(const std::string& label)
{
    return wxString::FromUTF8(separator_head()) + _(label) + wxString::FromUTF8(separator_tail());
}

wxBitmap* PresetComboBox::get_bmp(  std::string bitmap_key, bool wide_icons, const std::string& main_icon_name,
                                    bool is_compatible/* = true*/, bool is_system/* = false*/, bool is_single_bar/* = false*/,
                                    const std::string& filament_rgb/* = ""*/, const std::string& extruder_rgb/* = ""*/, const std::string& material_rgb/* = ""*/)
{
    // BBS: no icon
#if 1
    static wxBitmap bmp;
    return &bmp;
#else
    // If the filament preset is not compatible and there is a "red flag" icon loaded, show it left
    // to the filament color image.
    if (wide_icons)
        bitmap_key += is_compatible ? ",cmpt" : ",ncmpt";

    bitmap_key += is_system ? ",syst" : ",nsyst";
    bitmap_key += ",h" + std::to_string(icon_height);
    bool dark_mode = wxGetApp().dark_mode();
    if (dark_mode)
        bitmap_key += ",dark";
    bitmap_key += material_rgb;

    wxBitmap* bmp = bitmap_cache().find(bitmap_key);
    if (bmp == nullptr) {
        // Create the bitmap with color bars.
        std::vector<wxBitmap> bmps;
        if (wide_icons)
            // Paint a red flag for incompatible presets.
            bmps.emplace_back(is_compatible ? bitmap_cache().mkclear(norm_icon_width, icon_height) : m_bitmapIncompatible.bmp());

        if (m_type == Preset::TYPE_FILAMENT && !filament_rgb.empty())
        {
            // BBS
            // Paint a lock at the system presets.
            bmps.emplace_back(bitmap_cache().mkclear(space_icon_width, icon_height));
        }
        else
        {
            // BBS
#if 0
            // Paint the color bars.
            bmps.emplace_back(bitmap_cache().mkclear(thin_space_icon_width, icon_height));
            if (m_type == Preset::TYPE_SLA_MATERIAL)
                bmps.emplace_back(create_scaled_bitmap(main_icon_name, this, 16, false, material_rgb));
            else
                bmps.emplace_back(create_scaled_bitmap(main_icon_name));
#endif
            // Paint a lock at the system presets.
            bmps.emplace_back(bitmap_cache().mkclear(wide_space_icon_width, icon_height));
        }
        bmps.emplace_back(is_system ? create_scaled_bitmap("unlock_normal") : bitmap_cache().mkclear(norm_icon_width, icon_height));
        bmp = bitmap_cache().insert(bitmap_key, bmps);
    }

    return bmp;
#endif
}

wxBitmap *PresetComboBox::get_bmp(Preset const &preset)
{
    static wxBitmap sbmp;
    if (m_type == Preset::TYPE_FILAMENT) {
        Preset const & preset2 = &m_collection->get_selected_preset() == &preset ? m_collection->get_edited_preset() : preset;
        wxString color = preset2.config.opt_string("default_filament_colour", 0);
        wxColour clr(color);
        if (clr.IsOk()) {
            std::string bitmap_key = "default_filament_colour_" + color.ToStdString();
            wxBitmap *bmp        = bitmap_cache().find(bitmap_key);
            if (bmp == nullptr) {
                wxImage img(16, 16);
                if (clr.Red() > 224 && clr.Blue() > 224 && clr.Green() > 224) {
                    img.SetRGB(wxRect({0, 0}, img.GetSize()), 128, 128, 128);
                    img.SetRGB(wxRect({1, 1}, img.GetSize() - wxSize{2, 2}), clr.Red(), clr.Green(), clr.Blue());
                } else {
                    img.SetRGB(wxRect({0, 0}, img.GetSize()), clr.Red(), clr.Green(), clr.Blue());
                }
                bmp = new wxBitmap(img);
                bmp = bitmap_cache().insert(bitmap_key, *bmp);
            }
            return bmp;
        }
    }
    return &sbmp;
}

wxBitmap *PresetComboBox::get_bmp(std::string        bitmap_key,
                                  const std::string &main_icon_name,
                                  const std::string &next_icon_name,
                                    bool is_enabled/* = true*/, bool is_compatible/* = true*/, bool is_system/* = false*/)
{
    // BBS: no icon
#if 1
    static wxBitmap bmp;
    return &bmp;
#else
    bitmap_key += !is_enabled ? "_disabled" : "";
    bitmap_key += is_compatible ? ",cmpt" : ",ncmpt";
    bitmap_key += is_system ? ",syst" : ",nsyst";
    bitmap_key += ",h" + std::to_string(icon_height);
    if (wxGetApp().dark_mode())
        bitmap_key += ",dark";

    wxBitmap* bmp = bitmap_cache().find(bitmap_key);
    if (bmp == nullptr) {
        // Create the bitmap with color bars.
        std::vector<wxBitmap> bmps;
        bmps.emplace_back(m_type == Preset::TYPE_PRINTER ? create_scaled_bitmap(main_icon_name, this, 16, !is_enabled) :
                          is_compatible ? m_bitmapCompatible.bmp() : m_bitmapIncompatible.bmp());
        // Paint a lock at the system presets.
        bmps.emplace_back(is_system ? create_scaled_bitmap(next_icon_name, this, 16, !is_enabled) : bitmap_cache().mkclear(norm_icon_width, icon_height));
        bmp = bitmap_cache().insert(bitmap_key, bmps);
    }

    return bmp;
#endif
}

bool PresetComboBox::is_selected_physical_printer()
{
    auto selected_item = this->GetSelection();
    auto marker = reinterpret_cast<Marker>(this->GetClientData(selected_item));
    return marker == LABEL_ITEM_PHYSICAL_PRINTER;
}

bool PresetComboBox::selection_is_changed_according_to_physical_printers()
{
    if (m_type != Preset::TYPE_PRINTER || !is_selected_physical_printer())
        return false;

    PhysicalPrinterCollection& physical_printers = m_preset_bundle->physical_printers;

    std::string selected_string = this->GetString(this->GetSelection()).ToUTF8().data();

    std::string old_printer_full_name, old_printer_preset;
    if (physical_printers.has_selection()) {
        old_printer_full_name = physical_printers.get_selected_full_printer_name();
        old_printer_preset = physical_printers.get_selected_printer_preset_name();
    }
    else
        old_printer_preset = m_collection->get_edited_preset().name;
    // Select related printer preset on the Printer Settings Tab
    physical_printers.select_printer(selected_string);
    std::string preset_name = physical_printers.get_selected_printer_preset_name();

    // if new preset wasn't selected, there is no need to call update preset selection
    if (old_printer_preset == preset_name) {
        // we need just to update according Plater<->Tab PresetComboBox
        if (dynamic_cast<PlaterPresetComboBox*>(this)!=nullptr) {
            wxGetApp().get_tab(m_type)->update_preset_choice();
            // Synchronize config.ini with the current selections.
            m_preset_bundle->export_selections(*wxGetApp().app_config);
        }
        else if (dynamic_cast<TabPresetComboBox*>(this)!=nullptr)
            wxGetApp().sidebar().update_presets(m_type);

        this->update();
        return true;
    }

    Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
    if (tab)
        tab->select_preset(preset_name, false, old_printer_full_name);
    return true;
}

// ---------------------------------
// ***  PlaterPresetComboBox  ***
// ---------------------------------

PlaterPresetComboBox::PlaterPresetComboBox(wxWindow *parent, Preset::Type preset_type) :
    PresetComboBox(parent, preset_type, wxSize(25 * wxGetApp().em_unit(), 30 * wxGetApp().em_unit() / 10))
{
    GetDropDown().SetUseContentWidth(true,true);

    if (m_type == Preset::TYPE_FILAMENT)
    {
        // BBS: not show color picker
#if 0
        Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &event) {
            const Preset* selected_preset = m_collection->find_preset(m_preset_bundle->filament_presets[m_filament_idx]);
            // Wide icons are shown if the currently selected preset is not compatible with the current printer,
            // and red flag is drown in front of the selected preset.
            bool          wide_icons = selected_preset && !selected_preset->is_compatible;
            float scale = m_em_unit*0.1f;

            int shifl_Left = wide_icons ? int(scale * 16 + 0.5) : 0;
#if defined(wxBITMAPCOMBOBOX_OWNERDRAWN_BASED)
            shifl_Left  += int(scale * 4 + 0.5f); // IMAGE_SPACING_RIGHT = 4 for wxBitmapComboBox -> Space left of image
#endif
            int icon_right_pos = shifl_Left + int(scale * (24+4) + 0.5);
            int mouse_pos = event.GetLogicalPosition(wxClientDC(this)).x;
            if (mouse_pos < shifl_Left || mouse_pos > icon_right_pos ) {
                // Let the combo box process the mouse click.
                event.Skip();
                return;
            }

            // BBS
            // Swallow the mouse click and open the color picker.
            //change_extruder_color();
        });
#endif
    }

    // BBS
    if (m_type == Preset::TYPE_FILAMENT) {
        int em = wxGetApp().em_unit();
        clr_picker = new wxBitmapButton(parent, wxID_ANY, {}, wxDefaultPosition, wxSize(FromDIP(20), FromDIP(20)), wxBU_EXACTFIT | wxBU_AUTODRAW | wxBORDER_NONE);
        clr_picker->SetToolTip(_L("Click to pick filament color"));
        clr_picker->Bind(wxEVT_BUTTON, [this](wxCommandEvent& e) {
            const auto& slot_presets = m_preset_bundle->filament_presets;
            if (m_filament_idx < 0 || static_cast<size_t>(m_filament_idx) >= slot_presets.size()) {
                BOOST_LOG_TRIVIAL(warning) << "Filament color: invalid slot index=" << m_filament_idx;
                return;
            }
            const std::string preset_name = slot_presets[m_filament_idx];
            const Preset* selected_preset = m_collection->find_preset(preset_name, false);
            const auto* slot_colors = m_preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
            if (!selected_preset || !slot_colors || static_cast<size_t>(m_filament_idx) >= slot_colors->values.size()) {
                BOOST_LOG_TRIVIAL(warning) << "Filament color: missing preset or color, index=" << m_filament_idx
                                           << ", preset=" << preset_name;
                return;
            }
            const std::string display_name = Preset::remove_suffix_modified(GetValue().ToUTF8().data());
            if (m_filament_idx >= 0 && selected_preset != nullptr && !selected_preset->filament_id.empty()) {
                DynamicPrintConfig* cfg = &wxGetApp().preset_bundle->project_config;
                auto* color_option = cfg->option<ConfigOptionStrings>("filament_colour");
                wxColour current_color;
                if (color_option != nullptr && m_filament_idx >= 0 &&
                    m_filament_idx < static_cast<int>(color_option->values.size()))
                    current_color = FilamentColorAppearance::parse(color_option->values[m_filament_idx]);
                const auto current_appearance = FilamentColorAppearance::resolve(m_filament_idx, current_color);
                OfficialFilamentColorDialog official_dialog(this, selected_preset->filament_id,
                                                             current_color, from_u8(display_name),
                                                             current_appearance.colors, current_appearance.gradient);
                if (official_dialog.IsDataLoaded()) {
                    if (official_dialog.ShowModal() == wxID_OK) {
                        const auto selected_colors = official_dialog.GetSelectedColours();
                        const auto* live_colors = cfg->option<ConfigOptionStrings>("filament_colour");
                        if (!selected_colors.empty() && selected_colors.front().IsOk() && live_colors != nullptr &&
                            m_filament_idx >= 0 && m_filament_idx < static_cast<int>(live_colors->values.size())) {
                            const wxColour& selected_color = selected_colors.front();
                            auto colors = static_cast<ConfigOptionStrings*>(live_colors->clone());
                            const auto* live_multi = cfg->option<ConfigOptionStrings>("filament_multi_colour");
                            const auto* live_types = cfg->option<ConfigOptionStrings>("filament_colour_type");
                            auto multi = live_multi ? static_cast<ConfigOptionStrings*>(live_multi->clone()) : new ConfigOptionStrings();
                            auto types = live_types ? static_cast<ConfigOptionStrings*>(live_types->clone()) : new ConfigOptionStrings();
                            multi->values.resize(colors->values.size());
                            types->values.resize(colors->values.size(), "1");
                            colors->values[m_filament_idx] = wxString::Format("#%02X%02X%02X%02X", selected_color.Red(), selected_color.Green(), selected_color.Blue(), selected_color.Alpha()).ToStdString();
                            std::string serialized;
                            for (const auto& color : selected_colors) {
                                if (!serialized.empty()) serialized += ' ';
                                serialized += wxString::Format("#%02X%02X%02X%02X", color.Red(), color.Green(), color.Blue(), color.Alpha()).ToStdString();
                            }
                            multi->values[m_filament_idx] = serialized;
                            types->values[m_filament_idx] = official_dialog.IsSelectedGradient() ? "0" : "1";
                            DynamicPrintConfig cfg_new = *cfg;
                            cfg_new.set_key_value("filament_colour", colors);
                            cfg_new.set_key_value("filament_multi_colour", multi);
                            cfg_new.set_key_value("filament_colour_type", types);
                            cfg->apply(cfg_new);
                            wxGetApp().plater()->update_project_dirty_from_presets();
                            wxGetApp().preset_bundle->export_selections(*wxGetApp().app_config);
                            update();
                            wxGetApp().plater()->on_config_change(cfg_new);
                            wxGetApp().plater()->reset_scene_filament_source_snapshot();

                            wxCommandEvent* evt = new wxCommandEvent(EVT_FILAMENT_COLOR_CHANGED);
                            evt->SetInt(m_filament_idx);
                            wxQueueEvent(wxGetApp().plater(), evt);
                        }
                    }
                    return;
                }
            }

            m_clrData.SetColour(clr_picker->GetBackgroundColour());
            m_clrData.SetChooseFull(true);
            m_clrData.SetChooseAlpha(false);

            std::vector<std::string> colors = wxGetApp().app_config->get_custom_color_from_config();
            for (int i = 0; i < colors.size(); i++) {
                 m_clrData.SetCustomColour(i, string_to_wxColor(colors[i]));
            }
            wxColourDialog dialog(this, &m_clrData);
            dialog.SetTitle(_L("Please choose the filament colour"));
            if ( dialog.ShowModal() == wxID_OK )
            {
                m_clrData = dialog.GetColourData();
                if (colors.size() != CUSTOM_COLOR_COUNT) {
                    colors.resize(CUSTOM_COLOR_COUNT);
                }
                for (int i = 0; i < CUSTOM_COLOR_COUNT; i++) {
                    colors[i] = color_to_string(m_clrData.GetCustomColour(i));
                }
                wxGetApp().app_config->save_custom_color_to_config(colors);
                // get current color
                DynamicPrintConfig* cfg = &wxGetApp().preset_bundle->project_config;
                auto colors = static_cast<ConfigOptionStrings*>(cfg->option("filament_colour")->clone());
                wxColour clr(colors->values[m_filament_idx]);
                if (!clr.IsOk())
                    clr = wxColour(0, 0, 0); // Don't set alfa to transparence

                colors->values[m_filament_idx] = m_clrData.GetColour().GetAsString(wxC2S_HTML_SYNTAX).ToStdString();
                auto multi = static_cast<ConfigOptionStrings*>(cfg->option("filament_multi_colour")->clone());
                auto types = static_cast<ConfigOptionStrings*>(cfg->option("filament_colour_type")->clone());
                multi->values.resize(std::max(multi->values.size(), size_t(m_filament_idx + 1)));
                types->values.resize(std::max(types->values.size(), size_t(m_filament_idx + 1)), "1");
                multi->values[m_filament_idx] = colors->values[m_filament_idx];
                types->values[m_filament_idx] = "1";
                DynamicPrintConfig cfg_new = *cfg;
                cfg_new.set_key_value("filament_colour", colors);
                cfg_new.set_key_value("filament_multi_colour", multi);
                cfg_new.set_key_value("filament_colour_type", types);

                //wxGetApp().get_tab(Preset::TYPE_PRINTER)->load_config(cfg_new);
                cfg->apply(cfg_new);
                wxGetApp().plater()->update_project_dirty_from_presets();
                wxGetApp().preset_bundle->export_selections(*wxGetApp().app_config);
                update();
                wxGetApp().plater()->on_config_change(cfg_new);

                wxCommandEvent *evt = new wxCommandEvent(EVT_FILAMENT_COLOR_CHANGED);
                evt->SetInt(m_filament_idx);
                wxQueueEvent(wxGetApp().plater(), evt);
            }
        });
    }
    else {
        edit_btn = new ScalableButton(parent, wxID_ANY, "cog");
        edit_btn->SetToolTip(_L("Click to edit preset"));

        edit_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent)
            {
                // In a case of a physical printer, for its editing open PhysicalPrinterDialog
                if (m_type == Preset::TYPE_PRINTER
#ifdef __linux__
                    // To edit extruder color from the sidebar
                    || m_type == Preset::TYPE_FILAMENT
#endif //__linux__
                    )
                    show_edit_menu();
                else
                    switch_to_tab();
            });
#ifdef __linux__
        edit_btn->Hide();
#endif //__linux__
    }
}

PlaterPresetComboBox::~PlaterPresetComboBox()
{
    if (edit_btn)
        edit_btn->Destroy();

    // BBS.
    if (clr_picker)
        clr_picker->Destroy();
}

static void run_wizard(ConfigWizard::StartPage sp)
{
    wxGetApp().run_wizard(ConfigWizard::RR_USER, sp);
}

void PlaterPresetComboBox::OnSelect(wxCommandEvent &evt)
{
    auto selected_item = evt.GetSelection();

    auto marker = reinterpret_cast<Marker>(this->GetClientData(selected_item));
    if (marker >= LABEL_ITEM_DISABLED && marker < LABEL_ITEM_MAX) {
        this->SetSelection(m_last_selected);
        if ((LABEL_ITEM_WIZARD_ADD_PRINTERS == marker) || (LABEL_ITEM_WIZARD_ADD_NOZZLE == marker) ||
            (LABEL_ITEM_WIZARD_OTHER_PRINTER == marker))
        {
            evt.Skip();
            return;
        }
        evt.StopPropagation();
        if (marker == LABEL_ITEM_MARKER || marker == LABEL_ITEM_DISABLED)
            return;
        //if (marker == LABEL_ITEM_WIZARD_PRINTERS)
        //    show_add_menu();
        //else {
            ConfigWizard::StartPage sp = ConfigWizard::SP_WELCOME;
            switch (marker) {
            case LABEL_ITEM_WIZARD_PRINTERS: sp = ConfigWizard::SP_PRINTERS; break;
            case LABEL_ITEM_WIZARD_FILAMENTS: sp = ConfigWizard::SP_FILAMENTS; break;
            case LABEL_ITEM_WIZARD_MATERIALS: sp = ConfigWizard::SP_MATERIALS; break;
            default: break;
            }
            wxTheApp->CallAfter([sp]() { run_wizard(sp); });
        //}
        return;
    } else if (marker == LABEL_ITEM_PHYSICAL_PRINTER || m_last_selected != selected_item || m_collection->current_is_dirty()) {
        m_last_selected = selected_item;
        if (m_type == Preset::TYPE_FILAMENT && device_filament_for_item(selected_item) == nullptr) {
            update_ams_color();
            if (m_funcSelectedItemCb != nullptr)
                m_funcSelectedItemCb(m_last_selected);
        }
    }

    evt.Skip();
}

bool PlaterPresetComboBox::switch_to_tab()
{
    std::string filament_preset_name;
    if (m_type == Preset::TYPE_FILAMENT) {
        const auto& presets = m_preset_bundle->filament_presets;
        // Resolve the edit target before opening the dialog. Display aliases are
        // not unique; the filament slot stores the exact preset identity.
        if (m_filament_idx < 0 || static_cast<size_t>(m_filament_idx) >= presets.size()) {
            BOOST_LOG_TRIVIAL(warning) << "[FilamentEdit] edit_aborted: invalid slot index=" << m_filament_idx
                                       << ", slot_count=" << presets.size();
            return false;
        }
        filament_preset_name = presets[m_filament_idx];
        if (filament_preset_name.empty() || m_collection->find_preset(filament_preset_name, false) == nullptr) {
            BOOST_LOG_TRIVIAL(warning) << "[FilamentEdit] edit_aborted: preset not found, index=" << m_filament_idx
                                       << ", requested=" << filament_preset_name;
            return false;
        }
        if (GetSelection() < 0 || static_cast<unsigned int>(GetSelection()) >= GetCount()) {
            BOOST_LOG_TRIVIAL(warning) << "[FilamentEdit] edit_aborted: invalid combo selection=" << GetSelection()
                                       << ", index=" << m_filament_idx << ", requested=" << filament_preset_name;
            return false;
        }
    }
    Tab* tab = wxGetApp().get_tab(m_type);
    if (!tab)
        return false;

    auto prepare = [&]() {
        tab->restore_last_select_item();

        if (m_type == Preset::TYPE_FILAMENT) {
            const std::string selected_preset = into_u8(GetString(GetSelection()));
            if (!boost::algorithm::starts_with(selected_preset, Preset::suffix_modified())) {
                if (auto* filament_tab = dynamic_cast<TabFilament*>(tab))
                    filament_tab->set_active_extruder_by_preset_index(m_filament_idx);
                if (!tab->select_preset(filament_preset_name))
                    return false;
                tab->get_combo_box()->set_filament_idx(m_filament_idx);
            }
        }

        if (m_type == Preset::TYPE_PRINTER || m_type == Preset::TYPE_FILAMENT)
            wxGetApp().params_dialog()->panel()->OnPanelShowInit();
        return true;
    };

    if (tab->GetParent() == wxGetApp().params_panel()) {
        wxGetApp().mainframe->select_tab(MainFrame::tp3DEditor);
        return prepare();
    }
    return wxGetApp().params_dialog()->Popup(prepare);
}

void PlaterPresetComboBox::change_extruder_color()
{
    // get current color
    DynamicPrintConfig* cfg = &wxGetApp().preset_bundle->project_config;
    auto colors = static_cast<ConfigOptionStrings*>(cfg->option("filament_colour")->clone());
    wxColour clr(colors->values[m_filament_idx]);
    if (!clr.IsOk())
        clr = wxColour(0, 0, 0); // Don't set alfa to transparence

    auto data = new wxColourData();
    data->SetChooseFull(1);
    data->SetColour(clr);

    wxColourDialog dialog(this, data);
    dialog.CenterOnParent();
    if (dialog.ShowModal() == wxID_OK)
    {
        colors->values[m_filament_idx] = dialog.GetColourData().GetColour().GetAsString(wxC2S_HTML_SYNTAX).ToStdString();

        DynamicPrintConfig cfg_new = *cfg;
        cfg_new.set_key_value("filament_colour", colors);

        wxGetApp().get_tab(Preset::TYPE_PRINTER)->load_config(cfg_new);
        this->update();
        wxGetApp().plater()->on_config_change(cfg_new);
    }
}

void PlaterPresetComboBox::show_add_menu()
{
    wxMenu* menu = new wxMenu();

    append_menu_item(menu, wxID_ANY, _L("Add/Remove presets"), "",
        [](wxCommandEvent&) {
            wxTheApp->CallAfter([]() { run_wizard(ConfigWizard::SP_PRINTERS); });
        }, "menu_edit_preset", menu, []() { return true; }, wxGetApp().plater());

    wxGetApp().plater()->PopupMenu(menu);
}

void PlaterPresetComboBox::show_edit_menu()
{
    wxMenu* menu = new wxMenu();

    append_menu_item(menu, wxID_ANY, _L("Edit preset"), "",
        [this](wxCommandEvent&) { this->switch_to_tab(); }, "cog", menu, []() { return true; }, wxGetApp().plater());

#ifdef __linux__
    // To edit extruder color from the sidebar
    if (m_type == Preset::TYPE_FILAMENT) {
        append_menu_item(menu, wxID_ANY, _devL("Change extruder color"), "",
            [this](wxCommandEvent&) { this->change_extruder_color(); }, "blank_14", menu, []() { return true; }, wxGetApp().plater());
        wxGetApp().plater()->PopupMenu(menu);
        return;
    }
#endif //__linux__

    append_menu_item(menu, wxID_ANY, _L("Add/Remove presets"), "",
        [](wxCommandEvent&) {
            wxTheApp->CallAfter([]() { run_wizard(ConfigWizard::SP_PRINTERS); });
        }, "menu_edit_preset", menu, []() { return true; }, wxGetApp().plater());

    wxGetApp().plater()->PopupMenu(menu);
}

wxString PlaterPresetComboBox::get_preset_name(const Preset& preset)
{
    if (m_type == Preset::TYPE_FILAMENT && m_preset_bundle != nullptr)
        return from_u8(m_preset_bundle->get_preset_display_name_with_material_alias(m_type, preset));

    return process_preset_display_label(m_preset_bundle, preset, from_u8(preset.label(false)));
}

// Filament brand used to group the drop-down list, e.g. "Creality" or "Generic".
// This is the "filament_vendor" config value, NOT Preset::vendor: the latter is
// the config *bundle* vendor, which is the same for every system preset.
// User presets often do not carry the option themselves, so walk up "inherits".
std::string PlaterPresetComboBox::filament_brand_of(const Preset& preset) const
{
    const Preset* current = &preset;
    for (int depth = 0; current != nullptr && depth < 8; ++depth) {
        if (const auto* opt = current->config.opt<ConfigOptionStrings>("filament_vendor");
            opt != nullptr && !opt->values.empty() && !opt->values.front().empty())
            return opt->values.front();

        const std::string inherits = current->inherits();
        if (inherits.empty())
            break;
        current = m_collection->find_preset(inherits, false);
    }
    return std::string();
}

const DeviceFilamentChoice* PresetComboBox::device_filament_for_item(int item) const
{
    const auto it = m_device_filaments_by_item.find(item);
    return it == m_device_filaments_by_item.end() ? nullptr : &it->second;
}

std::string PresetComboBox::preset_name_for_item(int item) const
{
    const auto it = m_preset_names_by_item.find(item);
    return it == m_preset_names_by_item.end() ? std::string() : it->second;
}

// Only the compatible presets are shown.
// If an incompatible preset is selected, it is shown as well.
void PlaterPresetComboBox::update()
{
    if (m_type == Preset::TYPE_FILAMENT &&
        (m_preset_bundle->printers.get_edited_preset().printer_technology() == ptSLA ||
        m_preset_bundle->filament_presets.size() <= (size_t)m_filament_idx) )
        return;

    // Otherwise fill in the list from scratch.
    this->Freeze();
    this->Clear();
    m_preset_names_by_item.clear();
    m_device_filaments_by_item.clear();
    m_first_ams_filament = m_last_ams_filament = 0;
    invalidate_selection();

    bool selected_filament_unavailable = false;
    const Preset* selected_filament_preset = nullptr;
    std::string filament_color;
    if (m_type == Preset::TYPE_FILAMENT)
    {
        //unsigned char rgb[3];
        filament_color = m_preset_bundle->project_config.opt_string("filament_colour", (unsigned int) m_filament_idx);
        wxColor clr(filament_color);
        clr_picker->SetBackgroundColour(clr);
        clr_picker->SetBitmap(*get_extruder_color_icons(true)[m_filament_idx]);
#ifdef __WXOSX__
        clr_picker->SetLabel(clr_picker->GetLabel()); // Let setBezelStyle: be called
        clr_picker->Refresh();
#endif
        selected_filament_preset = m_collection->find_preset(m_preset_bundle->filament_presets[m_filament_idx]);
        if (!selected_filament_preset) {
            //can not find this filament, should be caused by project embedded presets, will be updated later
            selected_filament_preset = m_collection->find_preset("Default Filament");
            if (selected_filament_preset == nullptr)
                return;
        }
        //assert(selected_filament_preset);
    }

    bool has_selection = m_collection->get_selected_idx() != size_t(-1);
    const Preset* selected_preset = m_type == Preset::TYPE_FILAMENT ? selected_filament_preset : has_selection ? &m_collection->get_selected_preset() : nullptr;
    // Show wide icons if the currently selected preset is not compatible with the current printer,
    // and draw a red flag in front of the selected preset.
    bool wide_icons = selected_preset && !selected_preset->is_compatible;

    std::map<wxString, wxBitmap*> nonsys_presets;
    //BBS: add project embedded presets logic
    std::map<wxString, wxBitmap*>  project_embedded_presets;
    std::map<wxString, wxBitmap *> system_presets;
    std::map<wxString, std::string> nonsys_preset_names;
    std::map<wxString, std::string> project_preset_names;
    std::map<wxString, std::string> system_preset_names;
    std::map<wxString, wxString>   preset_descriptions;
    // Filament lists are grouped by brand: preset display name -> brand.
    std::map<wxString, wxString>   preset_vendors;

    //BBS:  move system to the end
    wxString selected_system_preset;
    wxString selected_user_preset;
    wxString tooltip;
    const std::deque<Preset>& presets = m_collection->get_presets();

    //BBS:  move system to the end
    /*if (!presets.front().is_visible)
        this->set_label_marker(this->Append(separator(L("System presets")), wxNullBitmap));*/

    for (size_t i = presets.front().is_visible ? 0 : m_collection->num_default_presets(); i < presets.size(); ++i)
    {
        const Preset& preset = presets[i];
        bool is_selected =  m_type == Preset::TYPE_FILAMENT ?
                            m_preset_bundle->filament_presets[m_filament_idx] == preset.name :
                            // The case, when some physical printer is selected
                            m_type == Preset::TYPE_PRINTER && m_preset_bundle->physical_printers.has_selection() ? false :
                            i == m_collection->get_selected_idx();

        if ((!preset.is_visible && !((m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_PRINT) && is_selected)) ||
            (!preset.is_compatible && !is_selected))
            continue;

        if (m_type == Preset::TYPE_FILAMENT && !m_preset_bundle->is_filament_compatible_with_single_diameter(preset)) {
            if (!is_selected)
                continue;
            // Keep an imported or previously selected material visible for replacement.
            selected_filament_unavailable = true;
        }

        const bool nozzle_layer_height_compatible =
            m_type != Preset::TYPE_PRINT || m_preset_bundle->is_print_preset_compatible_with_nozzle_variants(preset, true);
        if (!nozzle_layer_height_compatible && !is_selected)
            continue;

        bool single_bar = false;
        if (m_type == Preset::TYPE_FILAMENT)
        {
#if 0
            // Assign an extruder color to the selected item if the extruder color is defined.
            filament_rgb = is_selected ? selected_filament_preset->config.opt_string("filament_colour", 0) :
                                         preset.config.opt_string("filament_colour", 0);
            extruder_rgb = (is_selected && !filament_color.empty()) ? filament_color : filament_rgb;
            single_bar = filament_rgb == extruder_rgb;

            bitmap_key += single_bar ? filament_rgb : filament_rgb + extruder_rgb;
#endif
        }

        wxBitmap* bmp = get_bmp(preset);
        assert(bmp);

        const wxString name = get_preset_name(preset);
        wxString description = append_preset_compatibility_error(from_u8(preset.description), preset);
        if (m_type == Preset::TYPE_PRINT && nozzle_layer_height_compatible &&
            should_warn_about_layer_height(*m_preset_bundle, preset)) {
            if (!description.empty())
                description += "\n";
            description += _L("Outside recommended range") + "\n" +
                           _L("Usable, but printing quality may be affected.");
        }
        preset_descriptions.emplace(name, description);
        if (m_type == Preset::TYPE_FILAMENT) {
            preset_vendors.emplace(name, from_u8(filament_brand_of(preset)));
            if (is_selected) {
                // Several diameter recipes may share one material display name.
                // Keep this slot's actual recipe, including its display metadata.
                preset_descriptions[name] = description;
                preset_vendors[name] = from_u8(filament_brand_of(preset));
            }
        }

        if (preset.is_default || preset.is_system) {
            //BBS: move system to the end
            if (system_presets.emplace(name, bmp).second ||
                (m_type == Preset::TYPE_FILAMENT && is_selected)) {
                system_presets[name] = bmp;
                system_preset_names[name] = preset.name;
            }
            if (is_selected) {
                tooltip = get_tooltip(preset);
                selected_system_preset = name;
            }
            //Append(get_preset_name(preset), *bmp);
            //validate_selection(is_selected);
            //if (is_selected)
                //BBS set tooltip
            //    tooltip = get_tooltip(preset);
        }
        //BBS: add project embedded preset logic
        else if (preset.is_project_embedded)
        {
            if (project_embedded_presets.emplace(name, bmp).second ||
                (m_type == Preset::TYPE_FILAMENT && is_selected)) {
                project_embedded_presets[name] = bmp;
                project_preset_names[name] = preset.name;
            }
            if (is_selected) {
                selected_user_preset = name;
                tooltip = wxString::FromUTF8(preset.name.c_str());
            }
        }
        else
        {

            if (preset.m_is_user_printer_hidden)
            {
                if (nonsys_presets.emplace(name, bmp).second ||
                    (m_type == Preset::TYPE_FILAMENT && is_selected)) {
                    nonsys_presets[name] = bmp;
                    nonsys_preset_names[name] = preset.name;
                }
                if (is_selected)
                {
                    selected_user_preset = name;
                    //BBS set tooltip
                    tooltip = get_tooltip(preset);
                }
            }
        }
        //BBS: move system to the end
        //if (i + 1 == m_collection->num_default_presets())
        //    set_label_marker(Append(separator(L("System presets")), wxNullBitmap));
    }
    if (m_type == Preset::TYPE_FILAMENT && m_preset_bundle->is_cx_vendor()) {
        const auto choices = build_device_filament_choices(*m_preset_bundle, size_t(m_filament_idx));
        for (bool available : {true, false}) {
            bool header_added = false;
            for (const auto& choice : choices) {
                if (choice.enabled != available) continue;
                if (!header_added) {
                    set_label_marker(AppendGroupHeader(available ? _L("Available Nozzles") : _L("Unavailable")));
                    header_added = true;
                }
                const Preset* preset = m_collection->find_preset(choice.preset_name, false);
                const wxString text = choice.nozzle_diameter > 0.0 && preset != nullptr ? get_preset_name(*preset) :
                    (choice.requested_name.empty() && preset != nullptr ? get_preset_name(*preset) : from_u8(choice.requested_name));
                wxBitmap* icon = get_extruder_color_icon(choice.color, into_u8(choice.source_label), FromDIP(34), FromDIP(18), -1, "-cfs-menu");
                const int item = Append(text, icon != nullptr ? *icon : wxNullBitmap);
                m_device_filaments_by_item.emplace(item, choice);
                m_preset_names_by_item[item] = choice.preset_name;
                if (choice.nozzle_diameter > 0.0) {
                    const wxString flow = choice.nozzle_volume_type == nvtStandard ? _L("Standard") :
                        choice.nozzle_volume_type == nvtHighFlow ? _L("High Flow") : _L("TPU High Flow");
                    SetItemSuffix(item, wxString::Format("%g %s", choice.nozzle_diameter, flow));
                }
                SetItemTooltip(item, choice.source_label + "  " + text +
                    (choice.reason.empty() ? wxString() : "\n" + choice.reason));
                EnableItem(item, choice.enabled);
                if (!choice.enabled) set_label_marker(item, LABEL_ITEM_DISABLED);
            }
        }
    } else if (m_type == Preset::TYPE_FILAMENT && m_preset_bundle->is_bbl_vendor())
        add_ams_filaments(into_u8(selected_user_preset), true);

    // Only system filaments are grouped by brand. Project and user presets
    // appear directly under their respective section headers.
    const bool group_by_vendor = m_type == Preset::TYPE_FILAMENT;
    EnableItemIndents(group_by_vendor);

    // Appends one section, optionally splitting it into per-brand sub-groups.
    auto append_section = [&](const std::map<wxString, wxBitmap*>& presets,
                             const std::map<wxString, std::string>& preset_names,
                             const wxString&                      selected_name,
                             std::function<bool(const wxString&)>  skip,
                             bool                                  use_vendor_groups) {
        if (!group_by_vendor || !use_vendor_groups) {
            for (auto it = presets.begin(); it != presets.end(); ++it) {
                if (skip && skip(it->first))
                    continue;
                const int item_id = Append(it->first, *it->second);
                if (const auto name_it = preset_names.find(it->first); name_it != preset_names.end())
                    m_preset_names_by_item.emplace(item_id, name_it->second);
                SetItemTooltip(item_id, preset_descriptions[it->first]);
                if (group_by_vendor)
                    SetItemIndent(item_id, 1);
                validate_selection(m_type == Preset::TYPE_FILAMENT
                    ? preset_name_for_item(item_id) == m_preset_bundle->filament_presets[m_filament_idx]
                    : it->first == selected_name);
            }
            return;
        }

        // Bucket by brand, keeping both brands and series alphabetically sorted.
        std::map<wxString, std::vector<const std::pair<const wxString, wxBitmap*>*>> by_vendor;
        for (auto it = presets.begin(); it != presets.end(); ++it) {
            if (skip && skip(it->first))
                continue;
            wxString vendor = preset_vendors.count(it->first) ? preset_vendors[it->first] : wxString();
            if (vendor.IsEmpty())
                vendor = _L("Other");
            by_vendor[vendor].push_back(&*it);
        }

        for (auto& vendor_entry : by_vendor) {
            // Brand header: indented once and bold. LABEL_ITEM_MARKER (not
            // LABEL_ITEM_DISABLED) is what OnSelect's range check rejects.
            const int header_id = AppendGroupHeader(vendor_entry.first);
            set_label_marker(header_id, LABEL_ITEM_MARKER);
            SetItemIndent(header_id, 1);
            SetItemBold(header_id, true);

            for (const auto* preset_it : vendor_entry.second) {
                const int item_id = Append(preset_it->first, *preset_it->second);
                if (const auto name_it = preset_names.find(preset_it->first); name_it != preset_names.end())
                    m_preset_names_by_item.emplace(item_id, name_it->second);
                SetItemTooltip(item_id, preset_descriptions[preset_it->first]);
                SetItemIndent(item_id, 2);
                validate_selection(m_type == Preset::TYPE_FILAMENT
                    ? preset_name_for_item(item_id) == m_preset_bundle->filament_presets[m_filament_idx]
                    : preset_it->first == selected_name);
            }
        }
    };

    //BBS: add project embedded preset logic
    if (!project_embedded_presets.empty())
    {
        set_label_marker(Append(separator(L("Project-inside presets")), wxNullBitmap));
        append_section(project_embedded_presets, project_preset_names, selected_user_preset, nullptr, false);
    }
    if (!nonsys_presets.empty())
    {
        set_label_marker(Append(separator(L("User presets")), wxNullBitmap));
        append_section(nonsys_presets, nonsys_preset_names, selected_user_preset, nullptr, false);
    }
    //BBS: move system to the end
    if (!system_presets.empty())
    {
        const bool hide_default_filament =
            m_type == Preset::TYPE_FILAMENT &&
            (system_presets.size() != 1 || !project_embedded_presets.empty() || !nonsys_presets.empty());

        set_label_marker(Append(separator(L("System presets")), wxNullBitmap));
        append_section(system_presets, system_preset_names, selected_system_preset, [&](const wxString& name) {
            return hide_default_filament && name == "Default Filament";
        }, true);
    }

    //BBS: remove unused pysical printer logic
    /*if (m_type == Preset::TYPE_PRINTER)
    {
        // add Physical printers, if any exists
        if (!m_preset_bundle->physical_printers.empty()) {
            set_label_marker(Append(separator(L("Physical printers")), wxNullBitmap));
            const PhysicalPrinterCollection& ph_printers = m_preset_bundle->physical_printers;

            for (PhysicalPrinterCollection::ConstIterator it = ph_printers.begin(); it != ph_printers.end(); ++it) {
                for (const std::string& preset_name : it->get_preset_names()) {
                    Preset* preset = m_collection->find_preset(preset_name);
                    if (!preset || !preset->is_visible)
                        continue;
                    std::string main_icon_name, bitmap_key = main_icon_name = preset->printer_technology() == ptSLA ? "sla_printer" : m_main_bitmap_name;
                    wxBitmap* bmp = get_bmp(main_icon_name, wide_icons, main_icon_name);
                    assert(bmp);

                    set_label_marker(Append(from_u8(it->get_full_name(preset_name) + suffix(preset)), *bmp), LABEL_ITEM_PHYSICAL_PRINTER);
                    validate_selection(ph_printers.is_selected(it, preset_name));
                }
            }
        }
    }*/

    if (m_type == Preset::TYPE_PRINTER || m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_SLA_MATERIAL) {
        wxBitmap* bmp = get_bmp("edit_preset_list", wide_icons, "edit_uni");
        assert(bmp);

        if (m_type == Preset::TYPE_FILAMENT)
            set_label_marker(Append(separator(L("Add/Remove filaments")), *bmp), LABEL_ITEM_WIZARD_FILAMENTS);
        else if (m_type == Preset::TYPE_SLA_MATERIAL)
            set_label_marker(Append(separator(L("Add/Remove materials")), *bmp), LABEL_ITEM_WIZARD_MATERIALS);
        else {
            set_label_marker(Append(separator(L("Select/Remove printers(system presets)")), *bmp), LABEL_ITEM_WIZARD_PRINTERS);

            if (wxGetApp().app_config->get("role_type") != "0") {
                set_label_marker(Append(separator(L("Create Nozzle")), *bmp), LABEL_ITEM_WIZARD_ADD_NOZZLE);
                set_label_marker(Append(separator(L("Create printer")), *bmp), LABEL_ITEM_WIZARD_ADD_PRINTERS);
                //set_label_marker(Append(separator("ohter printer"), *bmp), LABEL_ITEM_WIZARD_OTHER_PRINTER);

            }
        }
    }

    update_selection();
    if (selected_filament_unavailable && GetSelection() != wxNOT_FOUND &&
        preset_name_for_item(GetSelection()) == m_preset_bundle->filament_presets[m_filament_idx]) {
        EnableItem(GetSelection(), false);
        set_label_marker(GetSelection(), LABEL_ITEM_DISABLED);
        SetItemTooltip(GetSelection(), _L("This nozzle specification is not supported."));
    }
    Thaw();

    if (!tooltip.IsEmpty()) {
#ifdef __WXMSW__
        // From the Windows 2004 the tooltip for preset combobox doesn't work after next call of SetTooltip()
        // (There was an issue, when tooltip doesn't appears after changing of the preset selection)
        // But this workaround seems to work: We should to kill tooltip and than set new tooltip value
        // See, https://groups.google.com/g/wx-users/c/mOEe3fgHrzk
        SetToolTip(NULL);
#endif
        SetToolTip(tooltip);
    }

#ifdef __WXMSW__
    // Use this part of code just on Windows to avoid of some layout issues on Linux
    // Update control min size after rescale (changed Display DPI under MSW)
    if (GetMinWidth() != 10 * m_em_unit)
        SetMinSize(wxSize(10 * m_em_unit, GetSize().GetHeight()));
#endif //__WXMSW__
}

void PlaterPresetComboBox::msw_rescale()
{
    PresetComboBox::msw_rescale();
    SetMinSize({-1, 30 * m_em_unit / 10});

    if (clr_picker)
        clr_picker->SetSize(20 * m_em_unit / 10, 20 * m_em_unit / 10);
    // BBS
    if (edit_btn != nullptr)
        edit_btn->msw_rescale();
}


// ---------------------------------
// ***  TabPresetComboBox  ***
// ---------------------------------

TabPresetComboBox::TabPresetComboBox(wxWindow* parent, Preset::Type preset_type) :
    // BBS: new layout
    PresetComboBox(parent, preset_type, wxSize(20 * wxGetApp().em_unit(), 30 * wxGetApp().em_unit() / 10))
{
}

void TabPresetComboBox::OnSelect(wxCommandEvent &evt)
{
    // Under OSX: in case of use of a same names written in different case (like "ENDER" and "Ender")
    // m_presets_choice->GetSelection() will return first item, because search in PopupListCtrl is case-insensitive.
    // So, use GetSelection() from event parameter
    auto selected_item = evt.GetSelection();

    auto marker = reinterpret_cast<Marker>(this->GetClientData(selected_item));
    if (marker >= LABEL_ITEM_DISABLED && marker < LABEL_ITEM_MAX) {
        this->SetSelection(m_last_selected);
        // BBS: Add/Remove filaments
        ConfigWizard::StartPage sp = ConfigWizard::SP_WELCOME;
        switch (marker) {
        case LABEL_ITEM_WIZARD_PRINTERS: sp = ConfigWizard::SP_PRINTERS; break;
        case LABEL_ITEM_WIZARD_FILAMENTS: sp = ConfigWizard::SP_FILAMENTS; break;
        case LABEL_ITEM_WIZARD_MATERIALS: sp = ConfigWizard::SP_MATERIALS; break;
        default: break;
        }
        if (sp != ConfigWizard::SP_WELCOME) {
            wxTheApp->CallAfter([this, sp]() {
                run_wizard(sp);
            });
        }
    }
    else if (on_selection_changed && (m_last_selected != selected_item || m_collection->current_is_dirty())) {
        m_last_selected = selected_item;
        // BBS: ams
        update_ams_color();
        on_selection_changed(selected_item);
    }

    evt.StopPropagation();
#ifdef __WXMSW__
    // From the Win 2004 preset combobox lose a focus after change the preset selection
    // and that is why the up/down arrow doesn't work properly
    // So, set the focus to the combobox explicitly
    this->SetFocus();
#endif
}

wxString TabPresetComboBox::get_preset_name(const Preset& preset)
{
    if (m_type == Preset::TYPE_FILAMENT && m_preset_bundle != nullptr)
        return from_u8(MaterialListManager::instance().display_name_with_material_alias(preset, true));

    if (m_type == Preset::TYPE_PRINTER)
        return printer_settings_preset_label(m_preset_bundle, preset);
    return process_preset_display_label(m_preset_bundle, preset, from_u8(preset.label(true)));
}

// Update the choice UI from the list of presets.
// If show_incompatible, all presets are shown, otherwise only the compatible presets are shown.
// If an incompatible preset is selected, it is shown as well.
void TabPresetComboBox::update()
{
    Freeze();
    Clear();
    m_preset_names_by_item.clear();
    invalidate_selection();

    const std::deque<Preset>& presets = m_collection->get_presets();

    struct PresetItem {
        wxBitmap* bitmap;
        bool enabled;
        std::string name;
        wxString description;
        bool selected;
    };
    // Keep separate rows for presets sharing a display alias.
    std::multimap<wxString, PresetItem> nonsys_presets;
    std::multimap<wxString, PresetItem> project_embedded_presets;
    std::multimap<wxString, PresetItem> system_presets;

    wxString selected = "";
    //BBS:  move system to the end
    /*if (!presets.front().is_visible)
        set_label_marker(Append(separator(L("System presets")), wxNullBitmap));*/
    size_t idx_selected = m_collection->get_selected_idx();

    if (m_type == Preset::TYPE_PRINTER && m_preset_bundle->physical_printers.has_selection()) {
        std::string sel_preset_name = m_preset_bundle->physical_printers.get_selected_printer_preset_name();
        Preset* preset = m_collection->find_preset(sel_preset_name);
        if (!preset)
            m_preset_bundle->physical_printers.unselect_printer();
    }

    for (size_t i = presets.front().is_visible ? 0 : m_collection->num_default_presets(); i < presets.size(); ++i)
    {
        const Preset& preset = presets[i];
        if ((!preset.is_visible && !((m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_PRINT) && i == idx_selected)) ||
            (!show_incompatible && !preset.is_compatible && i != idx_selected && !preset.is_project_embedded))
            continue;

        const bool nozzle_layer_height_compatible =
            m_type != Preset::TYPE_PRINT || m_preset_bundle->is_print_preset_compatible_with_nozzle_variants(preset, true);
        if (!nozzle_layer_height_compatible && i != idx_selected)
            continue;

        // marker used for disable incompatible printer models for the selected physical printer
        bool is_enabled = nozzle_layer_height_compatible && preset.compatibility_error.empty();

        wxBitmap* bmp = get_bmp(preset);
        assert(bmp);

        const wxString name = get_preset_name(preset);
        wxString description = append_preset_compatibility_error(from_u8(preset.description), preset);
        if (m_type == Preset::TYPE_PRINT && nozzle_layer_height_compatible &&
            should_warn_about_layer_height(*m_preset_bundle, preset)) {
            if (!description.empty())
                description += "\n";
            description += _L("Outside recommended range") + "\n" +
                           _L("Usable, but printing quality may be affected.");
        }
        const PresetItem item{bmp, is_enabled, preset.name, description, i == idx_selected};

        if (preset.is_default || preset.is_system) {
            //BBS: move system to the end
            system_presets.emplace(name, item);
            if (i == idx_selected)
                selected = name;
            //int item_id = Append(get_preset_name(preset), *bmp);
            //if (!is_enabled)
            //    set_label_marker(item_id, LABEL_ITEM_DISABLED);
            //validate_selection(i == idx_selected);
        }
        //BBS: add project embedded preset logic
        else if (preset.is_project_embedded)
        {
            //std::pair<wxBitmap*, bool> pair(bmp, is_enabled);
            project_embedded_presets.emplace(name, item);
            if (i == idx_selected)
                selected = name;
        }
        else
        {
            if (preset.m_is_user_printer_hidden)
            {
                nonsys_presets.emplace(name, item);
                if (i == idx_selected)
                    selected = name;
            }

        }
        //BBS: move system to the end
        //if (i + 1 == m_collection->num_default_presets())
        //    set_label_marker(Append(separator(L("System presets")), wxNullBitmap));
    }

    if (m_type == Preset::TYPE_FILAMENT && m_preset_bundle->is_bbl_vendor())
        add_ams_filaments(into_u8(selected));

    //BBS: add project embedded preset logic
    if (!project_embedded_presets.empty())
    {
        set_label_marker(Append(separator(L("Project-inside presets")), wxNullBitmap));
        for (auto it = project_embedded_presets.begin(); it != project_embedded_presets.end(); ++it) {
            int item_id = Append(it->first, *it->second.bitmap);
            m_preset_names_by_item[item_id] = it->second.name;
            SetItemTooltip(item_id, it->second.description);
            bool is_enabled = it->second.enabled;
            if (!is_enabled)
                set_label_marker(item_id, LABEL_ITEM_DISABLED);
            validate_selection(it->second.selected);
        }
    }
    if (!nonsys_presets.empty())
    {
        set_label_marker(Append(separator(L("User presets")), wxNullBitmap));
        for (auto it = nonsys_presets.begin(); it != nonsys_presets.end(); ++it) {
            int item_id = Append(it->first, *it->second.bitmap);
            m_preset_names_by_item[item_id] = it->second.name;
            SetItemTooltip(item_id, it->second.description);
            bool is_enabled = it->second.enabled;
            if (!is_enabled)
                set_label_marker(item_id, LABEL_ITEM_DISABLED);
            validate_selection(it->second.selected);
        }
    }
    //BBS: move system to the end
    if (!system_presets.empty())
    {
        set_label_marker(Append(separator(L("System presets")), wxNullBitmap));
        for (auto it = system_presets.begin(); it != system_presets.end(); ++it) {
            if (m_type == Preset::TYPE_PRINT && it->first == "Default Setting" && (system_presets.size() != 1 
                || (system_presets.size() == 1 && !project_embedded_presets.empty()) 
                || (system_presets.size() == 1 && !nonsys_presets.empty()))) {
                 continue;
            }
            int item_id = Append(it->first, *it->second.bitmap);
            m_preset_names_by_item[item_id] = it->second.name;
            SetItemTooltip(item_id, it->second.description);
            bool is_enabled = it->second.enabled;
            if (!is_enabled)
                set_label_marker(item_id, LABEL_ITEM_DISABLED);
            validate_selection(it->second.selected);
        }
    }

    if (m_type == Preset::TYPE_PRINTER)
    {
        //BBS: remove unused pysical printer logic
        /*// add Physical printers, if any exists
        if (!m_preset_bundle->physical_printers.empty()) {
            set_label_marker(Append(separator(L("Physical printers")), wxNullBitmap));
            const PhysicalPrinterCollection& ph_printers = m_preset_bundle->physical_printers;

            for (PhysicalPrinterCollection::ConstIterator it = ph_printers.begin(); it != ph_printers.end(); ++it) {
                for (const std::string& preset_name : it->get_preset_names()) {
                    Preset* preset = m_collection->find_preset(preset_name);
                    if (!preset || !preset->is_visible)
                        continue;
                    std::string main_icon_name = preset->printer_technology() == ptSLA ? "sla_printer" : m_main_bitmap_name;

                    wxBitmap* bmp = get_bmp(main_icon_name, main_icon_name, "", true, true, false);
                    assert(bmp);

                    set_label_marker(Append(from_u8(it->get_full_name(preset_name) + suffix(preset)), *bmp), LABEL_ITEM_PHYSICAL_PRINTER);
                    validate_selection(ph_printers.is_selected(it, preset_name));
                }
            }
        }*/

        // add "Add/Remove printers" item
        //std::string icon_name = "edit_uni";
        //wxBitmap* bmp = get_bmp("edit_preset_list, tab,", icon_name, "");
        //assert(bmp);

        //set_label_marker(Append(separator(L("Add/Remove printers")), *bmp), LABEL_ITEM_WIZARD_PRINTERS);
    }

    // BBS Add/Remove filaments select
    //wxBitmap* bmp = get_bmp("edit_preset_list", false, "edit_uni");
    //assert(bmp);
    //if (m_type == Preset::TYPE_FILAMENT)
    //    set_label_marker(Append(separator(L("Add/Remove filaments")), *bmp), LABEL_ITEM_WIZARD_FILAMENTS);
    //else if (m_type == Preset::TYPE_SLA_MATERIAL)
    //    set_label_marker(Append(separator(L("Add/Remove materials")), *bmp), LABEL_ITEM_WIZARD_MATERIALS);

    update_selection();
    if (idx_selected < presets.size())
        SetToolTip(get_tooltip(presets[idx_selected]));
    Thaw();
}

void TabPresetComboBox::msw_rescale()
{
    PresetComboBox::msw_rescale();
    // Theme changes also rescale the combo. Keep the process header at its
    // original field height so the page tabs and parameter list stay in place.
    const bool process_header = GetParent() && GetParent()->GetName() == "right_settings_preset_header";
    const int height = process_header ? FromDIP(settings_process_input_height) : 30 * m_em_unit / 10;
    const wxSize sz(20 * m_em_unit, height);
    SetMinSize(sz);
    SetSize(sz);
}

void TabPresetComboBox::update_dirty()
{
    // 1) Update the dirty flag of the current preset.
    m_collection->update_dirty();

    // 2) Update the labels.
    wxWindowUpdateLocker noUpdates(this);
    for (unsigned int ui_id = 0; ui_id < GetCount(); ++ui_id) {
        auto marker = reinterpret_cast<Marker>(this->GetClientData(ui_id));
        if (marker >= LABEL_ITEM_MARKER)
            continue;

        std::string   old_label = GetString(ui_id).utf8_str().data();
        std::string   preset_name = Preset::remove_suffix_modified(old_label);
        std::string   ph_printer_name;

        if (marker == LABEL_ITEM_PHYSICAL_PRINTER) {
            ph_printer_name = PhysicalPrinter::get_short_name(preset_name);
            preset_name = PhysicalPrinter::get_preset_name(preset_name);
        }

        if (m_type == Preset::TYPE_FILAMENT || m_type == Preset::TYPE_PRINT ||
            (m_type == Preset::TYPE_PRINTER && marker != LABEL_ITEM_PHYSICAL_PRINTER)) {
            preset_name = preset_name_for_item(static_cast<int>(ui_id));
            if (preset_name.empty())
                continue;
        }

        Preset* preset = m_collection->find_preset(preset_name, false);
        if (preset) {
            std::string new_label = into_u8(get_preset_name(*preset));

            if (marker == LABEL_ITEM_PHYSICAL_PRINTER)
                new_label = ph_printer_name + PhysicalPrinter::separator() + new_label;

            if (old_label != new_label) {
                SetString(ui_id, from_u8(new_label));
                SetItemBitmap(ui_id, *get_bmp(*preset));
                if (ui_id == GetSelection()) SetToolTip(from_u8(new_label)); // BBS
            }
        }
    }
#ifdef __APPLE__
    // wxWidgets on OSX do not upload the text of the combo box line automatically.
    // Force it to update by re-selecting.
    SetSelection(GetSelection());
#endif /* __APPLE __ */
}

} // namespace GUI
GUI::CalibrateFilamentComboBox::CalibrateFilamentComboBox(wxWindow *parent)
: PlaterPresetComboBox(parent, Preset::TYPE_FILAMENT)
{
    clr_picker->SetBackgroundColour(*wxWHITE);
    clr_picker->SetBitmap(*get_extruder_color_icon("#FFFFFFFF", "", FromDIP(20), FromDIP(20)));
    clr_picker->SetToolTip("");
    clr_picker->Bind(wxEVT_BUTTON, [this](wxCommandEvent& e) {});
}

GUI::CalibrateFilamentComboBox::~CalibrateFilamentComboBox()
{
}

void GUI::CalibrateFilamentComboBox::load_tray(DynamicPrintConfig &config)
{
    m_tray_name = config.opt_string("tray_name", 0u);
    m_filament_id = config.opt_string("filament_id", 0u);
    m_tag_uid = config.opt_string("tag_uid", 0u);
    m_filament_type  = config.opt_string("filament_type", 0u);
    m_filament_color = config.opt_string("filament_colour", 0u);
    m_filament_exist = config.opt_bool("filament_exist", 0u);
    wxColor clr(m_filament_color);
    clr_picker->SetBitmap(*get_extruder_color_icon(m_filament_color, m_tray_name, FromDIP(20), FromDIP(20)));
#ifdef __WXOSX__
    clr_picker->SetLabel(clr_picker->GetLabel()); // Let setBezelStyle: be called
    clr_picker->Refresh();
#endif
    if (!m_filament_exist) {
        SetValue(_L("Empty"));
        m_selected_preset = nullptr;
        m_is_compatible = false;
        clr_picker->SetBitmap(*get_extruder_color_icon("#F0F0F0FF", m_tray_name, FromDIP(20), FromDIP(20)));
    } else {
        auto &filaments = m_collection->get_presets();
        auto  iter      = std::find_if(filaments.begin(), filaments.end(), [this](auto &f) {
            bool is_compatible = m_preset_bundle->calibrate_filaments.find(&f) != m_preset_bundle->calibrate_filaments.end();
            return is_compatible && f.filament_id == m_filament_id;
            });
        //if (iter == filaments.end() && !m_filament_type.empty()) {
        //    auto filament_type = "Generic " + m_filament_type;
        //    iter               = std::find_if(filaments.begin(), filaments.end(),
        //                        [this , &filament_type](auto &f) {
        //            bool is_compatible = m_preset_bundle->calibrate_filaments.find(&f) != m_preset_bundle->calibrate_filaments.end();
        //            return is_compatible && f.is_system && boost::algorithm::starts_with(f.name, filament_type); });
        //}
        if (iter != filaments.end()) {
            m_selected_preset = &*iter;
            m_is_compatible = true;
            SetValue(get_preset_name(*iter));
        }
        else {
            m_selected_preset = nullptr;
            m_is_compatible = false;
            SetValue(_L("Incompatible"));
        }
        Enable();
    }
}

void GUI::CalibrateFilamentComboBox::update()
{
    if (m_preset_bundle->printers.get_edited_preset().printer_technology() == ptSLA)
        return;

    // Otherwise fill in the list from scratch.
    this->Freeze();
    this->Clear();
    invalidate_selection();

    const Preset* selected_filament_preset = nullptr;

    m_nonsys_presets.clear();
    m_system_presets.clear();

    wxString selected_preset = m_selected_preset ? get_preset_name(*m_selected_preset) : GetValue();

    wxString tooltip;
    const std::deque<Preset>& presets = m_collection->get_presets();

    for (size_t i = presets.front().is_visible ? 0 : m_collection->num_default_presets(); i < presets.size(); ++i)
    {
        const Preset& preset = presets[i];
        auto display_name = get_preset_name(preset);
        bool          is_selected   = m_selected_preset == &preset;
        if (m_preset_bundle->calibrate_filaments.empty()) {
            Thaw();
            return;
        }
        bool          is_compatible = m_preset_bundle->calibrate_filaments.find(&preset) != m_preset_bundle->calibrate_filaments.end();
        ;
        if (!preset.is_visible || (!is_compatible && !is_selected))
            continue;

        if (is_selected) {
            tooltip = get_tooltip(preset);
        }

        wxBitmap* bmp = get_bmp(preset);
        assert(bmp);

        if (preset.is_default || preset.is_system) {
            m_system_presets.emplace(display_name, std::make_pair( preset.name, bmp ));
        }
        else {
            m_nonsys_presets.emplace(display_name, std::make_pair( preset.name, bmp ));
        }

    }

    if (!m_nonsys_presets.empty())
    {
        set_label_marker(Append(separator(L("User presets")), wxNullBitmap));
        for (auto it = m_nonsys_presets.begin(); it != m_nonsys_presets.end(); ++it) {
            Append(it->first, *(it->second.second));
            validate_selection(it->first == selected_preset);
        }
    }
    if (!m_system_presets.empty())
    {
        set_label_marker(Append(separator(L("System presets")), wxNullBitmap));
        for (auto it = m_system_presets.begin(); it != m_system_presets.end(); ++it) {
            Append(it->first, *(it->second.second));
            validate_selection(it->first == selected_preset);
        }
    }

    update_selection();
    Thaw();

    SetToolTip(NULL);
}

void GUI::CalibrateFilamentComboBox::msw_rescale()
{
    if (clr_picker) {
        clr_picker->SetSize(FromDIP(20), FromDIP(20));
        clr_picker->SetBitmap(*get_extruder_color_icon(m_filament_color, m_tray_name, FromDIP(20), FromDIP(20)));
    }
    // BBS
    if (edit_btn != nullptr)
        edit_btn->msw_rescale();
}

void GUI::CalibrateFilamentComboBox::OnSelect(wxCommandEvent &evt)
{
    auto marker = reinterpret_cast<Marker>(this->GetClientData(evt.GetSelection()));
    if (marker >= LABEL_ITEM_DISABLED && marker < LABEL_ITEM_MAX) {
        this->SetSelection(evt.GetSelection() + 1);
        wxCommandEvent event(wxEVT_COMBOBOX);
        event.SetInt(evt.GetSelection() + 1);
        event.SetString(GetString(evt.GetSelection() + 1));
        wxPostEvent(this, event);
        return;
    }
    m_is_compatible = true;
    static_cast<FilamentComboBox*>(m_parent)->Enable(true);

    wxString display_name = evt.GetString();
    std::string preset_name;
    if (m_system_presets.find(evt.GetString()) != m_system_presets.end()) {
        preset_name = m_system_presets.at(display_name).first;
    }
    else if (m_nonsys_presets.find(evt.GetString()) != m_nonsys_presets.end()) {
        preset_name = m_nonsys_presets.at(display_name).first;
    }
    m_selected_preset       = m_collection->find_preset(preset_name);

    // if the selected preset is null, do not send tray_change event
    if (!m_selected_preset) {
        MessageDialog msg_dlg(nullptr, _L("The selected preset is null!"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    wxCommandEvent e(EVT_CALI_TRAY_CHANGED);
    e.SetEventObject(m_parent);
    wxPostEvent(m_parent, e);
}

} // namespace Slic3r
