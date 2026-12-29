#include "EditGCodeDialog.hpp"
#include "Widgets/DialogScroll.hpp"

#include <vector>
#include <string>

#include <wx/sizer.h>
#include <wx/scrolwin.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/button.h>
#include <wx/wupdlock.h>
#include <wx/dcbuffer.h>
#include <wx/display.h>
#include <wx/graphics.h>
#include <wx/panel.h>

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "format.hpp"
#include "Tab.hpp"
#include "wxExtensions.hpp"
#include "BitmapCache.hpp"
#include "ExtraRenderers.hpp"
#include "MsgDialog.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/TextInput.hpp"
#include "Plater.hpp"

#include "libslic3r/PlaceholderParser.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/Print.hpp"

namespace Slic3r {
namespace GUI {

//------------------------------------------
//          EditGCodeDialog
//------------------------------------------

namespace {
class PlaceholderHelpLabel final : public ::Label
{
public:
    using ::Label::Label;

#ifdef __WXMSW__
protected:
    wxSize DoGetBestClientSize() const override
    {
        // wxMSW pads static text by one pixel. With two labels in a line-scrolled
        // viewport that pixel leaves the previous line's descenders visible.
        wxSize size = ::Label::DoGetBestClientSize();
        const int line = GetCharHeight();
        if (line > 1 && size.y % line == 1)
            --size.y;
        return size;
    }
#endif
};

// Keep the editable text and the data view native. Only their surrounding
// frames are drawn, so the caret, selection and glyphs use the monitor DPI.
wxPanel* editor_pane(wxWindow* parent)
{
    auto* pane = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                             wxTAB_TRAVERSAL | wxCLIP_CHILDREN | wxFULL_REPAINT_ON_RESIZE | wxBORDER_NONE);
    pane->SetBackgroundStyle(wxBG_STYLE_PAINT);
    pane->Bind(wxEVT_PAINT, [pane](wxPaintEvent&) {
        wxAutoBufferedPaintDC dc(pane);
        dc.SetBackground(wxBrush(DialogStyle::Surface()));
        dc.Clear();
        if (auto gc = std::unique_ptr<wxGraphicsContext>(wxGraphicsContext::Create(dc))) {
            const auto size = pane->GetClientSize();
            const int line = pane->FromDIP(1);
            gc->SetPen(wxPen(DialogStyle::Divider(), line));
            gc->SetBrush(wxBrush(DialogStyle::Chrome()));
            gc->DrawRoundedRectangle(line * 0.5, line * 0.5, size.x - line, size.y - line, pane->FromDIP(5));
        }
    });
    pane->SetSizer(new wxBoxSizer(wxVERTICAL));
    return pane;
}
}

EditGCodeDialog::EditGCodeDialog(wxWindow* parent, const std::string& key, const std::string& value)
    : DPIDialog(parent, wxID_ANY, format_wxstr(_L("Edit Custom G-code (%1%)"), key),
                wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
{
    SetFont(::Label::Body_14);
    SetBackgroundColour(DialogStyle::Surface());
    SetForegroundColour(DialogStyle::Text());

    const int margin = FromDIP(16);
    const int gap = FromDIP(10);
    auto* content = new wxBoxSizer(wxVERTICAL);
    auto* heading = new wxStaticText(this, wxID_ANY, _L("Built-in placeholders (Double click item to add to G-code)"));
    heading->SetFont(::Label::Body_14);
    content->Add(heading, 0, wxEXPAND | wxLEFT | wxTOP | wxRIGHT, margin);

    auto* columns = new wxBoxSizer(wxHORIZONTAL);
    auto* placeholders = new wxBoxSizer(wxVERTICAL);
    m_search_bar = new TextInput(this, wxEmptyString);
    m_search_bar->SetMinSize(FromDIP(wxSize(180, 30)));
    auto* search = m_search_bar->GetTextCtrl();
    const wxString hint = _L("Search gcode placeholders");
    search->SetName(hint);
#ifdef __WXMSW__
    // Windows uses a fixed grey for cue banners, even on our dark surface.
    // Leave the live editor (including IME composition) entirely native.
    search->Bind(wxEVT_PAINT, [search, hint](wxPaintEvent& e) {
        if (search->HasFocus() || !search->IsEmpty()) {
            e.Skip();
            return;
        }
        wxPaintDC dc(search);
        dc.SetBackground(wxBrush(search->GetBackgroundColour()));
        dc.Clear();
        dc.SetFont(search->GetFont());
        dc.SetTextForeground(wxColour(wxGetApp().dark_mode() ? "#A8B2C0" : "#657181"));
        wxRect bounds = search->GetClientRect();
        bounds.Deflate(search->FromDIP(4), 0);
        dc.DrawLabel(wxControl::Ellipsize(hint, dc, wxELLIPSIZE_END, std::max(1, bounds.width)),
                     bounds, wxALIGN_LEFT | wxALIGN_CENTER_VERTICAL);
    });
    const auto refresh_hint = [search](wxFocusEvent& e) {
        if (search->IsEmpty())
            search->Refresh(false);
        e.Skip();
    };
    search->Bind(wxEVT_SET_FOCUS, refresh_hint);
    search->Bind(wxEVT_KILL_FOCUS, refresh_hint);
#else
    search->SetHint(hint);
#endif
    search->Bind(wxEVT_TEXT, [this](wxCommandEvent&) { on_search_update(); });
    m_search_bar->Bind(wxEVT_LEFT_DOWN, [this, search](wxMouseEvent& e) {
        if (!search->IsEmpty() && e.GetX() >= m_search_bar->GetClientSize().x - FromDIP(26))
            search->Clear();
        search->SetFocus();
    });
    search->Bind(wxEVT_CHAR_HOOK, [search](wxKeyEvent& e) {
        if (e.GetKeyCode() == WXK_ESCAPE && !search->IsEmpty())
            search->Clear();
        else
            e.Skip();
    });
    placeholders->Add(m_search_bar, 0, wxEXPAND | wxBOTTOM, gap);

    auto* tree_pane = editor_pane(this);
    m_params_list = new ParamsViewCtrl(tree_pane, wxDefaultSize);
    m_params_list->SetMinSize(FromDIP(wxSize(180, 128)));
    tree_pane->GetSizer()->Add(DialogStyle::ScrollArea(*m_params_list, true), 1, wxEXPAND | wxALL, FromDIP(6));
    placeholders->Add(tree_pane, 1, wxEXPAND);
    columns->Add(placeholders, 3, wxEXPAND);

    m_add_btn = new Button(this, wxEmptyString, "add_copies", 0, 16);
    m_add_btn->SetToolTip(_L("Add selected placeholder to G-code"));
    m_add_btn->SetName(_L("Add selected placeholder to G-code"));
    m_add_btn->SetPaddingSize(wxSize(0, 0));
    m_add_btn->SetMinSize(FromDIP(wxSize(30, 30)));
    DialogStyle::StyleAction(*m_add_btn);
    columns->Add(m_add_btn, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, gap);

    auto* code_pane = editor_pane(this);
    m_gcode_editor = DialogStyle::MultilineText(code_pane, from_u8(value));
    m_gcode_editor->SetMinSize(FromDIP(wxSize(240, 140)));
    m_gcode_editor->SetInsertionPointEnd();
    code_pane->GetSizer()->Add(DialogStyle::ScrollArea(*m_gcode_editor), 1, wxEXPAND | wxALL, FromDIP(8));
    columns->Add(code_pane, 5, wxEXPAND);
    content->Add(columns, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, margin);
    // Some descriptions are several paragraphs long. Keep them scrollable
    // independently of the code and placeholder tree, even on a small screen.
    m_help = new DialogStyle::ScrollView(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    m_help->SetSizer(new wxBoxSizer(wxVERTICAL));
    m_help->Bind(wxEVT_SIZE, [help = m_help](wxSizeEvent& e) {
        // The labels rewrap during the default size handler, after wxScrolledWindow
        // has already measured its virtual height. Recalculate with the new lines.
        help->Scroll(0, 0);
        help->CallAfter([help] { help->FitInside(); });
        e.Skip();
    });
    m_param_label = new PlaceholderHelpLabel(m_help, ::Label::Head_14, wxEmptyString, LB_AUTO_WRAP);
    m_param_description = new PlaceholderHelpLabel(m_help, ::Label::Body_14, wxEmptyString, LB_AUTO_WRAP);
    for (auto* text : {m_param_label, m_param_description}) {
        text->SetMinSize(wxSize(0, -1));
        m_help->GetSizer()->Add(text, 0, wxEXPAND);
    }
    content->Add(DialogStyle::ScrollArea(*m_help), 0, wxEXPAND | wxALL, margin);

    auto* ok = AddConfirmFooter(*content, _L("OK"));
    ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
    SetEscapeId(wxID_CANCEL);
    SetDefaultItem(ok);
    SetDialogContentSizer(content, true, HeaderSize::Compact);
    update_appearance();

    const wxDisplay display(parent ? parent : this);
    wxSize size = FromDIP(wxSize(1080, 696));
    if (display.IsOk()) {
        const auto available = display.GetClientArea().GetSize();
        size.DecTo(wxSize(available.x - 2 * margin, available.y - 2 * margin));
    }
    wxSize minimum = FromDIP(wxSize(660, 440));
    minimum.DecTo(size);
    SetMinSize(minimum);
    SetSize(size);
    Layout();
    CentreOnParent();

    init_params_list(key);
    bind_list_and_button();
    update_selection();
    m_gcode_editor->SetFocus();
}

EditGCodeDialog::~EditGCodeDialog()
{
    // To avoid redundant process of wxEVT_DATAVIEW_SELECTION_CHANGED after dialog distroing (on Linux)
    // unbind this event from params_list
    m_params_list->Unbind(wxEVT_DATAVIEW_SELECTION_CHANGED, &EditGCodeDialog::selection_changed, this);
}

std::string EditGCodeDialog::get_edited_gcode() const
{
    return into_u8(m_gcode_editor->GetValue());
}

void EditGCodeDialog::on_search_update()
{
    const wxString search_text = m_search_bar->GetTextCtrl()->GetValue().Lower();
    wxWindowUpdateLocker lock(m_params_list);
#ifdef __WXMSW__
    m_params_list->GetMainWindow()->UnsetToolTip();
#endif
    const bool has_search = !search_text.empty();
    if (m_has_search != has_search) {
        m_has_search = has_search;
        update_search_icon();
    }
    if (search_text.empty())
        m_params_list->model->FinishSearch();
    else
        m_params_list->model->RefreshSearch(search_text);
    // Reloading can leave a data view scrolled past the last match, with no
    // selection-change event. Start the new result set at its first group.
    wxDataViewItemArray groups;
    if (m_params_list->model->GetChildren(wxDataViewItem(), groups))
        m_params_list->EnsureVisible(groups[0]);
    update_selection();
}

static ParamType get_type(const std::string& opt_key, const ConfigOptionDef& opt_def)
{
    return opt_def.is_scalar() ? ParamType::Scalar : ParamType::Vector;
}

void EditGCodeDialog::init_params_list(const std::string& custom_gcode_name)
{
    const auto& custom_gcode_placeholders = custom_gcode_specific_placeholders();
    const auto& specific_params = custom_gcode_placeholders.count(custom_gcode_name) > 0 ?
                                  custom_gcode_placeholders.at(custom_gcode_name) : t_config_option_keys({});

    // Add slicing states placeholders

    wxDataViewItem slicing_state = m_params_list->AppendGroup(_L("[Global] Slicing State"), "custom-gcode_slicing-state_global");
    if (!cgp_ro_slicing_states_config_def.empty()) {
        wxDataViewItem read_only = m_params_list->AppendSubGroup(slicing_state, _L("Read Only"), "lock_closed");
        for (const auto& [opt_key, def]: cgp_ro_slicing_states_config_def.options)
            m_params_list->AppendParam(read_only, get_type(opt_key, def), opt_key);
    }

    if (!cgp_rw_slicing_states_config_def.empty()) {
        wxDataViewItem read_write = m_params_list->AppendSubGroup(slicing_state, _L("Read Write"), "lock_open");
        for (const auto& [opt_key, def] : cgp_rw_slicing_states_config_def.options)
            m_params_list->AppendParam(read_write, get_type(opt_key, def), opt_key);
    }

    // add other universal params, which are related to slicing state
    if (!cgp_other_slicing_states_config_def.empty()) {
        slicing_state = m_params_list->AppendGroup(_L("Slicing State"), "custom-gcode_slicing-state");
        for (const auto& [opt_key, def] : cgp_other_slicing_states_config_def.options)
            m_params_list->AppendParam(slicing_state, get_type(opt_key, def), opt_key);
    }

    // Add universal placeholders

    {
        // Add print statistics subgroup

        if (!cgp_print_statistics_config_def.empty()) {
            wxDataViewItem statistics = m_params_list->AppendGroup(_L("Print Statistics"), "custom-gcode_stats");
            for (const auto& [opt_key, def] : cgp_print_statistics_config_def.options)
                m_params_list->AppendParam(statistics, get_type(opt_key, def), opt_key);
        }

        // Add objects info subgroup

        if (!cgp_objects_info_config_def.empty()) {
            wxDataViewItem objects_info = m_params_list->AppendGroup(_L("Objects Info"), "custom-gcode_object-info");
            for (const auto& [opt_key, def] : cgp_objects_info_config_def.options)
                m_params_list->AppendParam(objects_info, get_type(opt_key, def), opt_key);
        }

        // Add  dimensions subgroup

        if (!cgp_dimensions_config_def.empty()) {
            wxDataViewItem dimensions = m_params_list->AppendGroup(_L("Dimensions"), "custom-gcode_measure");
            for (const auto& [opt_key, def] : cgp_dimensions_config_def.options)
                m_params_list->AppendParam(dimensions, get_type(opt_key, def), opt_key);
        }

        // Add temperature subgroup

        if (!cgp_temperatures_config_def.empty()) {
            wxDataViewItem temperatures = m_params_list->AppendGroup(_L("Temperatures"), "custom-gcode_temperature");
            for (const auto& [opt_key, def] : cgp_temperatures_config_def.options)
                m_params_list->AppendParam(temperatures, get_type(opt_key, def), opt_key);
        }

        // Add timestamp subgroup

        if (!cgp_timestamps_config_def.empty()) {
            wxDataViewItem dimensions = m_params_list->AppendGroup(_L("Timestamps"), "custom-gcode_time");
            for (const auto& [opt_key, def] : cgp_timestamps_config_def.options)
                m_params_list->AppendParam(dimensions, get_type(opt_key, def), opt_key);
        }
    }

    // Add specific placeholders

    if (!specific_params.empty()) {
        wxDataViewItem group = m_params_list->AppendGroup(format_wxstr(_L("Specific for %1%"), custom_gcode_name), "custom-gcode_gcode");
        for (const auto& opt_key : specific_params)
            if (auto def = custom_gcode_specific_config_def.get(opt_key); def && def->type != coNone) {
                m_params_list->AppendParam(group, get_type(opt_key, *def), opt_key);
            }
        m_params_list->Expand(group);
    }

    // Add placeholders from presets

    wxDataViewItem presets = add_presets_placeholders();
    // add other params which are related to presets
    if (!cgp_other_presets_config_def.empty())
        for (const auto& [opt_key, def] : cgp_other_presets_config_def.options)
            m_params_list->AppendParam(presets, get_type(opt_key, def), opt_key);
}

wxDataViewItem EditGCodeDialog::add_presets_placeholders()
{
    auto get_set_from_vec = [](const std::vector<std::string>&vec) {
        return std::set(vec.begin(), vec.end());
    };

    const bool  is_fff      = wxGetApp().plater()->printer_technology() == ptFFF;
    const std::set<std::string> print_options    = get_set_from_vec(is_fff ? Preset::print_options()    : Preset::sla_print_options());
    const std::set<std::string> material_options = get_set_from_vec(is_fff ? Preset::filament_options() : Preset::sla_material_options());
    const std::set<std::string> printer_options  = get_set_from_vec(is_fff ? Preset::printer_options()  : Preset::sla_printer_options());
    const auto full_config = wxGetApp().preset_bundle->full_config();
    const auto& tab_list    = wxGetApp().tabs_list;

    Tab* tab_print;
    Tab* tab_filament;
    Tab* tab_printer;
    for (const auto tab : tab_list) {
        if (tab->m_type == Preset::TYPE_PRINT)
            tab_print = tab;
        else if (tab->m_type == Preset::TYPE_FILAMENT)
            tab_filament = tab;
        else if (tab->m_type == Preset::TYPE_PRINTER)
            tab_printer = tab;
    }


    // Orca: create subgroups from the pages of the tabs
    auto init_from_tab = [this, full_config](wxDataViewItem parent, Tab* tab, const set<string>& preset_keys){
        set extra_keys(preset_keys);
        for (const auto& page : tab->m_pages) {
            // ORCA: Pull icons from tabs for subgroups, icons are hidden on tabs
            std::string icon_name = "empty"; // use empty icon if not defined
            for (const auto& icons_list : tab->m_icon_index) {
                if (icons_list.second == page->iconID()) {
                    icon_name = icons_list.first;
                    break;
                }
            }
            wxDataViewItem subgroup = m_params_list->AppendSubGroup(parent, page->title(), icon_name); // Use icon instead empty icon

            std::set<std::string> opt_keys;
            for (const auto& optgroup : page->m_optgroups)
                for (const auto& opt : optgroup->opt_map())
                    opt_keys.emplace(opt.first);

            for (const auto& opt_key : opt_keys)
                if (const ConfigOption* optptr = full_config.optptr(opt_key)) {
                    extra_keys.erase(opt_key);
                    m_params_list->AppendParam(subgroup, optptr->is_scalar() ? ParamType::Scalar : ParamType::Vector, opt_key);
                }
        }
        for (auto opt_key : extra_keys)
            if (const ConfigOption* optptr = full_config.optptr(opt_key))
                m_params_list->AppendParam(parent, optptr->is_scalar() ? ParamType::Scalar : ParamType::Vector, opt_key);
    };

    wxDataViewItem group = m_params_list->AppendGroup(_L("Presets"), "cog");

    wxDataViewItem print = m_params_list->AppendSubGroup(group, _L("Print settings"), "process");
    init_from_tab(print, tab_print, print_options);

    wxDataViewItem material = m_params_list->AppendSubGroup(group, _(is_fff ? L("Filament settings") : L("SLA Materials settings")), is_fff ? "filament" : "resin");
    init_from_tab(material, tab_filament, material_options);

    wxDataViewItem printer = m_params_list->AppendSubGroup(group, _L("Printer settings"), is_fff ? "printer" : "sla_printer");
    init_from_tab(printer, tab_printer, printer_options);

    return group;
}

void EditGCodeDialog::add_selected_value_to_gcode()
{
    const wxString val = m_params_list->GetSelectedValue();
    if (val.IsEmpty())
        return;

    m_gcode_editor->WriteText(m_gcode_editor->GetInsertionPoint() == m_gcode_editor->GetLastPosition() ? "\n" + val : val);

    if (val.Last() == ']') {
        const long new_pos = m_gcode_editor->GetInsertionPoint();
        if (val[val.Len() - 2] == '[')
            m_gcode_editor->SetInsertionPoint(new_pos - 1);          // set cursor into brackets
        else
            m_gcode_editor->SetSelection(new_pos - 17, new_pos - 1); // select "current_extruder"
    }

    m_gcode_editor->SetFocus();
}

void EditGCodeDialog::selection_changed(wxDataViewEvent&)
{
    update_selection();
}

void EditGCodeDialog::update_selection()
{
    wxString label;
    wxString description;

    const std::string opt_key = m_params_list->GetSelectedParamKey();
    if (!opt_key.empty()) {
        const ConfigOptionDef*    def     { nullptr };

        for (const ConfigDef* config: std::initializer_list<const ConfigDef*> {
                 &custom_gcode_specific_config_def,
                 &cgp_ro_slicing_states_config_def,
                 &cgp_rw_slicing_states_config_def,
                 &cgp_other_slicing_states_config_def,
                 &cgp_print_statistics_config_def,
                 &cgp_objects_info_config_def,
                 &cgp_dimensions_config_def,
                 &cgp_temperatures_config_def,
                 &cgp_timestamps_config_def,
                 &cgp_other_presets_config_def
             }) {
            if (config->has(opt_key)) {
                def = config->get(opt_key);
                break;
            }
        }
        // Orca: move below checking for def in custom defined gcode placeholders
        // This allows custom placeholders to override the default ones for this dialog
        // Override custom def if selection is within the preset category
        if (!def || m_params_list->GetSelectedTopLevelCategory() == "Presets") {
            const auto full_config = wxGetApp().preset_bundle->full_config();
            if (const ConfigDef* config_def = full_config.def(); config_def && config_def->has(opt_key)) {
                def = config_def->get(opt_key);
            }
        }

            if (def) {
                const ConfigOptionType scalar_type = def->is_scalar() ? def->type : static_cast<ConfigOptionType>(def->type - coVectorType);
                wxString type_str = scalar_type == coNone           ? "none" :
                                                     scalar_type == coFloat          ? "float" :
                                                     scalar_type == coInt            ? "integer" :
                                                     scalar_type == coString         ? "string" :
                                                     scalar_type == coPercent        ? "percent" :
                                                     scalar_type == coFloatOrPercent ? "float or percent" :
                                                     scalar_type == coPoint          ? "point" :
                                                     scalar_type == coBool           ? "bool" :
                                                     scalar_type == coEnum           ? "enum" : "undef";
                if (!def->is_scalar())
                    type_str += "[]";

                label = (!def || (def->full_label.empty() && def->label.empty()) ) ? format_wxstr("%1%  (%2%)", opt_key, type_str) :
                        (!def->full_label.empty() && !def->label.empty() ) ?
                                                                                    format_wxstr("%1% > %2%  (%3%)", _(def->full_label), _(def->label), type_str) :
                                                                                    format_wxstr("%1%  (%2%)", def->label.empty() ? _(def->full_label) : _(def->label), type_str);

                if (def)
                    description = _(def->tooltip);
            }
            else
                label = "Undef optptr";
    }

    // Keep the exact insertion text accessible even with a narrow or deeply indented tree.
    const wxString placeholder = m_params_list->GetSelectedValue();
    if (!placeholder.empty() && !label.Contains(placeholder))
        label = placeholder + L"  \u2014  " + label;

    m_add_btn->Enable(!opt_key.empty());
    m_help->Scroll(0, 0);
    m_param_label->SetLabelText(label.empty() ? _L("Select placeholder") : label);
    m_param_description->SetLabelText(description);
    m_param_description->Show(!description.empty());
    const int line = m_param_description->GetCharHeight();
    m_help->SetScrollRate(0, line);
    m_help->SetMinSize(wxSize(0, m_param_label->GetCharHeight() + (description.empty() ? 0 : 3 * line)));
    Layout();
    m_help->FitInside();
    const auto item = m_params_list->GetSelection();
    if (item.IsOk())
        m_params_list->EnsureVisible(item);
}

void EditGCodeDialog::bind_list_and_button()
{
    m_params_list->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, &EditGCodeDialog::selection_changed, this);

    m_params_list->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED, [this](wxDataViewEvent& ) {
        add_selected_value_to_gcode();
    });

    m_add_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        add_selected_value_to_gcode();
    });
}

void EditGCodeDialog::update_search_icon()
{
    const auto clear_icon = wxGetApp().dark_mode() ? "preset_editor_close_dark" : "preset_editor_close_light";
    m_search_bar->SetTrailingIcon(m_has_search ? wxString(clear_icon) : wxString(), 14);
}

void EditGCodeDialog::update_appearance()
{
    const bool dark = wxGetApp().dark_mode();
    SetBackgroundColour(DialogStyle::Surface());
    SetForegroundColour(DialogStyle::Text());
    m_search_bar->SetIcon(dark ? "search" : "search_light");
    update_search_icon();
#ifdef __WXMSW__
    m_search_bar->GetTextCtrl()->SetMargins(FromDIP(4));
#endif

    // CJK labels need the same UI font as the rest of the dialog. Reserve
    // the fixed-pitch font for the code itself.
    m_params_list->SetFont(::Label::Body_14);
    m_params_list->SetRowHeight(FromDIP(26));
    auto code_font = wxGetApp().code_font();
#ifdef __WXMSW__
    code_font.SetFaceName("Consolas");
    code_font.WXAdjustToPPI(GetDPI());
#endif
    m_gcode_editor->SetFont(code_font);
    for (wxWindow* field : {static_cast<wxWindow*>(m_params_list), static_cast<wxWindow*>(m_gcode_editor)}) {
        field->GetParent()->SetBackgroundColour(DialogStyle::Chrome());
        field->SetBackgroundColour(DialogStyle::Chrome());
        field->SetForegroundColour(DialogStyle::Text());
    }
    m_help->SetBackgroundColour(DialogStyle::Surface());
    for (auto* text : {m_param_label, m_param_description}) {
        text->SetBackgroundColour(DialogStyle::Surface());
        text->SetForegroundColour(DialogStyle::Text());
    }
    m_add_btn->Rescale();
    RefreshDialogChrome();
}

void EditGCodeDialog::on_dpi_changed(const wxRect&)
{
    update_appearance();
    update_selection();
}

void EditGCodeDialog::on_sys_color_changed()
{
    update_appearance();
}

const std::map<ParamType, std::string> ParamsInfo {
//    Type                      BitmapName
    { ParamType::Scalar,        "custom-gcode_single"          },
    { ParamType::Vector,        "custom-gcode_vector"          },
    { ParamType::FilamentVector,"custom-gcode_vector-index" },
};

static void make_bold(wxString& str)
{
#if defined(SUPPORTS_MARKUP) && !defined(__APPLE__)
    str = format_wxstr("<b>%1%</b>", str);
#endif
}

static void highlight(wxString& str)
{
#if defined(SUPPORTS_MARKUP) && !defined(__APPLE__)
    str = format_wxstr(wxGetApp().dark_mode() ? "<span bgcolor=\"#225C40\">%1%</span>" :
                                                 "<span bgcolor=\"#BDF3D2\">%1%</span>", str);
#endif
}

// ----------------------------------------------------------------------------
//                  ParamsModelNode: a node inside ParamsModel
// ----------------------------------------------------------------------------

ParamsNode::ParamsNode(const wxString& group_name, const std::string& icon_name, wxDataViewCtrl* ctrl)
: icon_name(icon_name)
, text(group_name)
, m_ctrl(ctrl)
, m_bold(true)
{
}

ParamsNode::ParamsNode( ParamsNode *        parent,
                        const wxString&     sub_group_name,
                        const std::string&  icon_name,
                        wxDataViewCtrl* ctrl)
    : m_parent(parent)
    , icon_name(icon_name)
    , text(sub_group_name)
    , m_ctrl(ctrl)
    , m_bold(true)
{
}

ParamsNode::ParamsNode( ParamsNode*         parent,
                        ParamType           param_type,
                        const std::string&  param_key,
                        wxDataViewCtrl* ctrl)
    : m_parent(parent)
    , m_param_type(param_type)
    , m_container(false)
    , param_key(param_key)
    , m_ctrl(ctrl)
{
    text = from_u8(param_key);
    if (param_type == ParamType::Vector)
        text += "[]";
    else if (param_type == ParamType::FilamentVector)
        text += "[current_extruder]";

    icon_name = ParamsInfo.at(param_type);
}

wxString ParamsNode::GetFormattedText()
{
    wxString formatted_text(text);
    if (m_highlight_index) {
        wxString substr = formatted_text.substr(m_highlight_index->first, m_highlight_index->second);
        formatted_text  = formatted_text.Remove(m_highlight_index->first, m_highlight_index->second);
        highlight(substr);
        formatted_text.insert(m_highlight_index->first, substr);
    }

    if (m_bold)
        make_bold(formatted_text);

    return formatted_text;
}

void ParamsNode::StartSearch()
{
    const wxDataViewItem item(this);
    m_expanded_before_search = m_ctrl->IsExpanded(item);
    if (!GetChildren().empty())
        for (const auto& child : GetChildren())
            child->StartSearch();
}

void ParamsNode::RefreshSearch(const wxString& search_text)
{
    if (!GetChildren().empty())
        for (auto& child : GetChildren())
            child->RefreshSearch(search_text);

    if (GetEnabledChildren().empty())
        if (auto pos = text.find(search_text); IsParamNode() && pos != wxString::npos) {
            m_highlight_index = make_unique<pair<int, int>>(pos, search_text.Len());
            Enable();
        } else {
            Disable();
        }
    else
        Enable();
}

void ParamsNode::FinishSearch()
{
    Enable();
    m_highlight_index.reset();
    const wxDataViewItem item(this);
    if (!GetChildren().empty())
        for (const auto& child : GetChildren())
            child->FinishSearch();
    m_expanded_before_search ? m_ctrl->Expand(item) : m_ctrl->Collapse(item);
}

wxDataViewItemArray ParamsNode::GetEnabledChildren() {
    wxDataViewItemArray array;
    for (const std::unique_ptr<ParamsNode>& child : m_children)
        if (child->IsEnabled())
            array.Add(wxDataViewItem(child.get()));
    return array;
}


// ----------------------------------------------------------------------------
//                  ParamsModel
// ----------------------------------------------------------------------------

ParamsModel::ParamsModel()
{
}

wxDataViewItem ParamsModel::AppendGroup(const wxString&    group_name,
                                        const std::string& icon_name)
{
    m_group_nodes.emplace_back(std::make_unique<ParamsNode>(group_name, icon_name, m_ctrl));

    wxDataViewItem parent(nullptr);
    wxDataViewItem child((void*)m_group_nodes.back().get());

    ItemAdded(parent, child);
    m_ctrl->Expand(parent);
    return child;
}

wxDataViewItem ParamsModel::AppendSubGroup(wxDataViewItem       parent,
                                           const wxString&      sub_group_name,
                                           const std::string&   icon_name)
{
    ParamsNode* parent_node = static_cast<ParamsNode*>(parent.GetID());
    if (!parent_node)
        return wxDataViewItem(0);

    parent_node->Append(std::make_unique<ParamsNode>(parent_node, sub_group_name, icon_name, m_ctrl));
    const wxDataViewItem  sub_group_item((void*)parent_node->GetChildren().back().get());

    ItemAdded(parent, sub_group_item);
    return sub_group_item;
}

wxDataViewItem ParamsModel::AppendParam(wxDataViewItem      parent,
                                        ParamType           param_type,
                                        const std::string&  param_key)
{
    ParamsNode* parent_node = static_cast<ParamsNode*>(parent.GetID());
    if (!parent_node)
        return wxDataViewItem(0);

    parent_node->Append(std::make_unique<ParamsNode>(parent_node, param_type, param_key, m_ctrl));

    const wxDataViewItem  child_item((void*)parent_node->GetChildren().back().get());

    ItemAdded(parent, child_item);
    return child_item;
}

wxString ParamsModel::GetParamName(wxDataViewItem item)
{
    if (item.IsOk()) {
        ParamsNode* node = static_cast<ParamsNode*>(item.GetID());
        if (node->IsParamNode())
            return node->text;
    }
    return wxEmptyString;
}

std::string ParamsModel::GetParamKey(wxDataViewItem item)
{
    if (item.IsOk()) {
        ParamsNode* node = static_cast<ParamsNode*>(item.GetID());
        return node->param_key;
    }
    return std::string();
}

std::string ParamsModel::GetTopLevelCategory(wxDataViewItem item)
{
    if (item.IsOk()) {
        ParamsNode* node = static_cast<ParamsNode*>(item.GetID());
        while (!node->IsGroupNode())
            node = node->GetParent();
        return node->text.ToStdString();
    }
    return std::string();
}

void ParamsModel::RefreshSearch(const wxString& search_text)
{
    if (!m_currently_searching) { // if not currently searching, save expansion state for all items
        for (const auto& node : m_group_nodes)
            node->StartSearch();
        m_currently_searching = true;
    }

    for (const auto& node : m_group_nodes)
        node->RefreshSearch(search_text); //Enable/Disable node based on search

    Cleared(); //Reload the model into the control

    for (const auto& node : m_group_nodes) // (re)expand all
        m_ctrl->ExpandChildren(wxDataViewItem(node.get()));
}

void ParamsModel::FinishSearch()
{
    RefreshSearch("");
    Cleared();
    if (m_currently_searching) {
        for (const auto& node : m_group_nodes)
            node->FinishSearch();
        m_currently_searching = false;
    }
}

wxDataViewItem ParamsModel::Delete(const wxDataViewItem& item)
{
    auto ret_item = wxDataViewItem(nullptr);
    ParamsNode* node = static_cast<ParamsNode*>(item.GetID());
    if (!node)      // happens if item.IsOk()==false
        return ret_item;

    // first remove the node from the parent's array of children;
    // NOTE: m_group_nodes is only a vector of _pointers_
    //       thus removing the node from it doesn't result in freeing it
    ParamsNodePtrArray& children = node->GetChildren();
    // Delete all children
    while (!children.empty())
        Delete(wxDataViewItem(children.back().get()));

    auto node_parent = node->GetParent();

    ParamsNodePtrArray& parents_children = node_parent ? node_parent->GetChildren() : m_group_nodes;
    auto it = find_if(parents_children.begin(), parents_children.end(),
                                                   [node](std::unique_ptr<ParamsNode>& child) { return child.get() == node; });
    assert(it != parents_children.end());
    it = parents_children.erase(it);

    if (it != parents_children.end())
        ret_item = wxDataViewItem(it->get());

    wxDataViewItem parent(node_parent);
    // set m_container to FALSE if parent has no child
    if (node_parent) {
#ifndef __WXGTK__
        if (node_parent->GetChildren().empty())
            node_parent->SetContainer(false);
#endif //__WXGTK__
        ret_item = parent;
    }

    // notify control
    ItemDeleted(parent, item);
    return ret_item;
}

void ParamsModel::Clear()
{
    while (!m_group_nodes.empty())
        Delete(wxDataViewItem(m_group_nodes.back().get()));
}

void ParamsModel::GetValue(wxVariant& variant, const wxDataViewItem& item, unsigned int col) const
{
    assert(item.IsOk());

    ParamsNode* node = static_cast<ParamsNode*>(item.GetID());
    if (col == (unsigned int)0)
#ifdef __linux__
//        variant << wxDataViewIconText(node->GetFormattedText(), get_bmp_bundle(node->icon_name)->GetIconFor(m_ctrl->GetParent())); //TODO: update to bundle with wx update
    {
        wxIcon icon;
        icon.CopyFromBitmap(create_scaled_bitmap(node->icon_name, m_ctrl->GetParent()));
        variant << wxDataViewIconText(node->GetFormattedText(), icon);
    }
#else
//        variant << DataViewBitmapText(node->GetFormattedText(), get_bmp_bundle(node->icon_name)->GetBitmapFor(m_ctrl->GetParent())); //TODO: update to bundle with wx update
        variant << DataViewBitmapText(node->GetFormattedText(), create_scaled_bitmap(node->icon_name, m_ctrl->GetParent()));
#endif //__linux__
    else
        wxLogError("DiffModel::GetValue: wrong column %d", col);
}

bool ParamsModel::SetValue(const wxVariant& variant, const wxDataViewItem& item, unsigned int col)
{
    assert(item.IsOk());

    ParamsNode* node = static_cast<ParamsNode*>(item.GetID());
    if (col == (unsigned int)0) {
#ifdef __linux__
        wxDataViewIconText data;
        data << variant;
        node->icon = data.GetIcon();
#else
        DataViewBitmapText data;
        data << variant;
        node->icon = data.GetBitmap();
#endif
        node->text = data.GetText();
        return true;
    }

    wxLogError("DiffModel::SetValue: wrong column");
    return false;
}

wxDataViewItem ParamsModel::GetParent(const wxDataViewItem&item) const
{
    // the invisible root node has no parent
    if (!item.IsOk())
        return wxDataViewItem(nullptr);

    ParamsNode* node = static_cast<ParamsNode*>(item.GetID());

    if (node->IsGroupNode())
        return wxDataViewItem(nullptr);

    return wxDataViewItem((void*)node->GetParent());
}

bool ParamsModel::IsContainer(const wxDataViewItem& item) const
{
    // the invisble root node can have children
    if (!item.IsOk())
        return true;

    ParamsNode* node = static_cast<ParamsNode*>(item.GetID());
    return node->IsContainer();
}
unsigned int ParamsModel::GetChildren(const wxDataViewItem& parent, wxDataViewItemArray& array) const
{
    ParamsNode* parent_node = (ParamsNode*)parent.GetID();

    if (parent_node == nullptr) {
        for (const auto& group : m_group_nodes)
            if (group->IsEnabled())
                array.Add(wxDataViewItem((void*)group.get()));
    }
    else  {
        const ParamsNodePtrArray& children = parent_node->GetChildren();
        for (const std::unique_ptr<ParamsNode>& child : children)
            if (child->IsEnabled())
                array.Add(wxDataViewItem((void*)child.get()));
    }

    return array.Count();
}
unsigned int ParamsModel::GetColumnCount() const { return 1; }
wxString     ParamsModel::GetColumnType(unsigned int col) const {
#ifdef __linux__
    return wxT("wxDataViewIconText");
#else
    return wxT("DataViewBitmapText");
#endif
}

// ----------------------------------------------------------------------------
//                  ParamsViewCtrl
// ----------------------------------------------------------------------------

ParamsViewCtrl::ParamsViewCtrl(wxWindow *parent, wxSize size)
    : wxDataViewCtrl(parent, wxID_ANY, wxDefaultPosition, size, wxDV_SINGLE | wxDV_NO_HEADER | wxBORDER_NONE),
    m_em_unit(em_unit(parent))
{
    model = new ParamsModel();
    this->AssociateModel(model);
    model->SetAssociatedControl(this);

#ifdef __linux__
    wxDataViewIconTextRenderer* rd = new wxDataViewIconTextRenderer();
#ifdef SUPPORTS_MARKUP
    rd->EnableMarkup(true);
#endif
    wxDataViewColumn* column = new wxDataViewColumn("", rd, 0, 20 * m_em_unit, wxALIGN_TOP, wxDATAVIEW_COL_RESIZABLE | wxDATAVIEW_CELL_INERT);
#else
    wxDataViewColumn* column = new wxDataViewColumn("", new BitmapTextRenderer(true, wxDATAVIEW_CELL_INERT), 0, 20 * m_em_unit, wxALIGN_TOP, wxDATAVIEW_COL_RESIZABLE);
#endif //__linux__
    this->AppendColumn(column);
    this->SetExpanderColumn(column);
#ifdef __WXMSW__
    auto* rows = GetMainWindow();
    rows->Bind(wxEVT_MOTION, [this, rows](wxMouseEvent& event) {
        wxDataViewItem item;
        wxDataViewColumn* column = nullptr;
        HitTest(ScreenToClient(rows->ClientToScreen(event.GetPosition())), item, column);
        const wxString value = GetValue(item);
        if (value != rows->GetToolTipText())
            rows->SetToolTip(value);
        event.Skip();
    });
#endif
}

wxDataViewItem ParamsViewCtrl::AppendGroup(const wxString& group_name, const std::string& icon_name)
{
    return model->AppendGroup(group_name, icon_name);
}

wxDataViewItem ParamsViewCtrl::AppendSubGroup(  wxDataViewItem      parent,
                                                const wxString&     sub_group_name,
                                                const std::string&  icon_name)
{
    return model->AppendSubGroup(parent, sub_group_name, icon_name);
}

wxDataViewItem ParamsViewCtrl::AppendParam( wxDataViewItem      parent,
                                            ParamType           param_type,
                                            const std::string&  param_key)
{
    return model->AppendParam(parent, param_type, param_key);
}

wxString ParamsViewCtrl::GetValue(wxDataViewItem item)
{
    return model->GetParamName(item);
}

wxString ParamsViewCtrl::GetSelectedValue()
{
    return model->GetParamName(this->GetSelection());
}

std::string ParamsViewCtrl::GetSelectedParamKey()
{
    return model->GetParamKey(this->GetSelection());
}

std::string ParamsViewCtrl::GetSelectedTopLevelCategory()
{
    return model->GetTopLevelCategory(this->GetSelection());
}

void ParamsViewCtrl::CheckAndDeleteIfEmpty(wxDataViewItem item)
{
    wxDataViewItemArray children;
    model->GetChildren(item, children);
    if (children.IsEmpty())
        model->Delete(item);
}

void ParamsViewCtrl::Clear()
{
    model->Clear();
}

void ParamsViewCtrl::Rescale(int em/* = 0*/)
{
//    model->Rescale();
    Refresh();
}
}}    // namespace Slic3r::GUI
