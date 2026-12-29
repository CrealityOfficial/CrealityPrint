#include "calib_dlg.hpp"
#include "Widgets/DialogRaster.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "I18N.hpp"
#include "Widgets/HoverBorderIcon.hpp"
#include "libslic3r/Utils.hpp"
#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/filefn.h>
#include <wx/panel.h>
#include "MainFrame.hpp"
#include <string>
namespace Slic3r { namespace GUI {

static constexpr int MAX_PA_PATTERN_COUNT = 21;
    
wxBoxSizer* create_item_checkbox(wxString title, wxWindow* parent, bool* value, CheckBox*& checkbox)
{
    wxBoxSizer* m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 5);

    checkbox = new ::CheckBox(parent);
    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxSize(-1, -1), 0);
    checkbox_title->SetForegroundColour(wxColour(144, 144, 144));
    checkbox_title->SetFont(::Label::Body_13);
    checkbox_title->Wrap(-1);
    m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    checkbox->SetValue(true);

    checkbox->Bind(wxEVT_TOGGLEBUTTON, [parent, checkbox, value](wxCommandEvent& e) {
        (*value) = (*value) ? false : true;
        e.Skip();
        });

    return m_sizer_checkbox;
}

namespace {

constexpr int calibration_form_width = 330;
constexpr int calibration_options_width = 440;

wxBoxSizer* calibration_section(wxWindow* parent, const wxString& title, wxSizer* content)
{
    auto* section = new wxBoxSizer(wxVERTICAL);
    auto* heading = new wxBoxSizer(wxHORIZONTAL);
    auto* label = new wxStaticText(parent, wxID_ANY, title);
    style_settings_heading(*label);
    auto* divider = new wxPanel(parent);
    divider->SetBackgroundStyle(wxBG_STYLE_PAINT);
    divider->SetMinSize(wxSize(-1, parent->FromDIP(1)));
    divider->Bind(wxEVT_PAINT, [divider](wxPaintEvent&) {
        wxPaintDC dc(divider);
        dc.SetBackground(wxBrush(DialogStyle::Divider()));
        dc.Clear();
    });
    heading->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, parent->FromDIP(8));
    heading->Add(divider, 1, wxALIGN_CENTER_VERTICAL);
    section->Add(heading, 0, wxEXPAND | wxBOTTOM, parent->FromDIP(8));
    section->Add(content, 0, wxEXPAND);
    return section;
}

TextInput* add_calibration_input(wxWindow* parent, wxBoxSizer& form, const wxString& label,
                                 const wxString& value, const wxString& unit, long style = wxTE_CENTRE)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxStaticText(parent, wxID_ANY, label);
    auto* input = new TextInput(parent, value, unit, wxEmptyString, wxDefaultPosition,
                                parent->FromDIP(wxSize(112, 28)), style);
    row->Add(text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, parent->FromDIP(16));
    row->AddStretchSpacer();
    row->Add(input, 0, wxALIGN_CENTER_VERTICAL);
    if (form.GetItemCount() != 0)
        form.AddSpacer(parent->FromDIP(8));
    form.Add(row, 0, wxEXPAND);
    return input;
}

Button* add_calibration_footer(wxDialog* parent, wxBoxSizer& layout, wxSizer* body,
                               int minimum_width, const wxString& label, bool show_cancel = false)
{
    // These are lower bounds. Wider option rows and translated labels still
    // determine the fitted dialog width.
    body->SetMinSize(parent->FromDIP(wxSize(minimum_width, -1)));
    const int inset = parent->FromDIP(16);
    layout.Add(body, 1, wxEXPAND | wxALL, inset);

    auto* footer = new wxPanel(parent);
    DialogStyle::StyleFooter(*footer);
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->AddStretchSpacer();
    const auto add_action = [footer, actions](const wxString& text, bool primary) {
        auto* button = new Button(footer, text);
        DialogStyle::StyleAction(*button, primary);
        button->SetPaddingSize(footer->FromDIP(wxSize(10, 0)));
        button->SetMinSize(footer->FromDIP(DialogStyle::action_size_dip()));
        actions->Add(button, 0, wxALIGN_CENTER_VERTICAL);
        return button;
    };
    if (show_cancel) {
        auto* cancel = add_action(_L("Cancel"), false);
        cancel->Bind(wxEVT_BUTTON, [parent](wxCommandEvent&) { parent->EndModal(wxID_CANCEL); });
        actions->AddSpacer(parent->FromDIP(8));
    }
    auto* confirm = add_action(label, true);
    DialogStyle::SetFooterActions(*footer, actions, 12);
    layout.Add(footer, 0, wxEXPAND);
    return confirm;
}

void refresh_calibration_theme(wxDialog& dialog)
{
    wxGetApp().UpdateDlgDarkUI(&dialog);
    const wxColour surface = DialogStyle::Surface();
    const wxColour text = DialogStyle::Text();
    dialog.SetBackgroundColour(surface);
    for (wxWindow* child : dialog.GetChildren()) {
        if (auto* label = dynamic_cast<wxStaticText*>(child)) {
            label->SetBackgroundColour(surface);
            label->SetForegroundColour(text);
        } else if (auto* tile = dynamic_cast<ImgBtn*>(child)) {
            // Reserve green for the selected flow sample. Keyboard focus
            // and hover can be on different samples when the dialog opens.
            StateColor border;
            border.append(wxColour("#15BF59"), StateColor::Checked);
            border.append(wxColour("#8693A3"), StateColor::Hovered);
            border.append(DialogStyle::Divider(), StateColor::Normal);
            StateColor fill;
            fill.append(DialogStyle::SelectedRow(), StateColor::Checked);
            fill.append(DialogStyle::Chrome(), StateColor::Normal);
            tile->SetBackgroundColour(surface);
            tile->SetBorderColor(border);
            tile->SetBackgroundColor(fill);
        }
    }
    dialog.Refresh();
}

void apply_calibration_theme(wxDialog& dialog)
{
    refresh_calibration_theme(dialog);
    dialog.Bind(wxEVT_SHOW, [&dialog, dark = wxGetApp().dark_mode()](wxShowEvent& event) mutable {
        const bool current_dark = wxGetApp().dark_mode();
        if (event.IsShown() && current_dark != dark) {
            dark = current_dark;
            refresh_calibration_theme(dialog);
        }
        event.Skip();
    });
}

} // namespace

PA_Calibration_Dlg::PA_Calibration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("PA Calibration"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    iExtruderTypeSeletion = 0;
    imethod = 0;
    SetFont(wxGetApp().normal_font());

    auto* body = new wxBoxSizer(wxVERTICAL);
    auto* choices = new wxBoxSizer(wxHORIZONTAL);

    auto* extruder = new wxBoxSizer(wxHORIZONTAL);
    m_radioNear = new StyledRadioButton(this, _L("DDE"), wxRB_GROUP);
    m_radioFar = new StyledRadioButton(this, _L("Bowden"));
    m_radioNear->SetValue(true);
    extruder->Add(m_radioNear, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));
    extruder->Add(m_radioFar, 0, wxALIGN_CENTER_VERTICAL);
    choices->Add(calibration_section(this, _L("Extruder type"), extruder), 0, wxEXPAND | wxRIGHT, FromDIP(24));

    auto* method = new wxBoxSizer(wxHORIZONTAL);
    m_radioPA = new StyledRadioButton(this, _L("PA Tower"), wxRB_GROUP);
    m_radioLine = new StyledRadioButton(this, _L("PA Line"));
    m_radioV = new StyledRadioButton(this, _L("PA Pattern"));
    m_radioPA->SetValue(true);
    method->Add(m_radioPA, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));
    method->Add(m_radioLine, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(16));
    method->Add(m_radioV, 0, wxALIGN_CENTER_VERTICAL);
    choices->Add(calibration_section(this, _L("Method"), method), 1, wxEXPAND);
    body->Add(choices, 0, wxEXPAND | wxBOTTOM, FromDIP(16));

    auto* settings = new wxBoxSizer(wxVERTICAL);
    m_tiStartPA = add_calibration_input(this, *settings, _L("Start PA: "), wxEmptyString, wxEmptyString,
                                      wxTE_CENTRE | wxTE_PROCESS_ENTER | wxALIGN_RIGHT);
    m_tiStartPA->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiEndPA = add_calibration_input(this, *settings, _L("End PA: "), wxEmptyString, wxEmptyString,
                                      wxTE_CENTRE | wxTE_PROCESS_ENTER);
    m_tiPAStep = add_calibration_input(this, *settings, _L("PA step: "), wxEmptyString, wxEmptyString,
                                      wxTE_CENTRE | wxTE_PROCESS_ENTER);
    m_tiBedTemp = add_calibration_input(this, *settings, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    body->Add(calibration_section(this, _L("Settings"), settings), 0, wxEXPAND);

    m_cbPrintNum = new CheckBox(this);
    m_cbPrintNum->Hide();

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_options_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &PA_Calibration_Dlg::on_start, this);
    m_radioNear->Bind(wxEVT_RADIOBUTTON, &PA_Calibration_Dlg::on_extruder_type_changed, this);
    m_radioFar->Bind(wxEVT_RADIOBUTTON, &PA_Calibration_Dlg::on_extruder_type_changed, this);
    m_radioPA->Bind(wxEVT_RADIOBUTTON, &PA_Calibration_Dlg::on_method_changed, this);
    m_radioLine->Bind(wxEVT_RADIOBUTTON, &PA_Calibration_Dlg::on_method_changed, this);
    m_radioV->Bind(wxEVT_RADIOBUTTON, &PA_Calibration_Dlg::on_method_changed, this);
    Bind(wxEVT_SHOW, &PA_Calibration_Dlg::on_show, this);

    reset_params();
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

// 获取选中状态的函数
int PA_Calibration_Dlg::GetSelectedMethod()
{
    if (m_radioPA->GetValue()) {
        return m_selectedMethod = 0; // PA塔
    } else if (m_radioLine->GetValue()) {
        return m_selectedMethod = 1; // 划线模式
    } else if (m_radioV->GetValue()) {
        return m_selectedMethod = 2; // V形模式
    }
    return -1; // 无选中（理论上不会发生）
}

// 获取选中状态的函数
int PA_Calibration_Dlg::GetSelectedExtruderType()
{
    if (m_radioNear->GetValue()) {
        return m_selectedExtruderType=0; // 近程挤出机
    } else if (m_radioFar->GetValue()) {
        return m_selectedExtruderType = 1; // 远程挤出机
    }
    return -1; // 无选中（理论上不会发生）
}


void PA_Calibration_Dlg::reset_params()
{
    GetSelectedExtruderType();
    GetSelectedMethod();

    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));
    // creality add bed temp
    m_bedTempValue                = 50;
    auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
    ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
    if (bed_type_opt != nullptr) {
        BedType atype = (BedType) bed_type_opt->getInt();
        if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
            ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
            if (textured_plate_temp && !textured_plate_temp->empty()) {
                m_bedTempValue    = textured_plate_temp->values[0];
                m_params.bed_type = BedType::btPTE;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
            ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
            if (customized_plate_temp && !customized_plate_temp->empty()) {
                m_bedTempValue    = customized_plate_temp->values[0];
                m_params.bed_type = BedType::btDEF;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
            ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("epoxy_resin_plate_temp"));
            if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                m_params.bed_type = BedType::btER;
            }
        } else {
            // BedType::btPEI
            ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
            if (hot_plate_temp && !hot_plate_temp->empty()) {
                m_bedTempValue    = hot_plate_temp->values[0];
                m_params.bed_type = BedType::btPEI;
            }
        }
    }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
    bool isempty = m_tiEndPA->GetTextCtrl()->GetValue().empty();
    switch (m_selectedMethod) {
        case 1:
            m_params.mode = CalibMode::Calib_PA_Line;
            if (m_selectedExtruderType != iExtruderTypeSeletion || m_selectedMethod != imethod || isempty) {
                if (m_selectedExtruderType == 0) { //近端
                    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));
                    m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.1));
                    m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.002));
                } 
                else { //远端
                    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));
                    m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(1.0));
                    m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.02));
                }
            }
            m_cbPrintNum->SetValue(true);
            m_cbPrintNum->Enable(true);
            break;
        case 2:
            m_params.mode = CalibMode::Calib_PA_Pattern;
            if (m_selectedExtruderType != iExtruderTypeSeletion || m_selectedMethod != imethod || isempty) {
                if (m_selectedExtruderType == 0) { //近端
                    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));
                    m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.08));
                    m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.005));
                } else { //远端
                    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));
                    m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(1.0));
                    m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.05));
                }
            }
            m_cbPrintNum->SetValue(true);
            m_cbPrintNum->Enable(false);
            break;
        default:
            m_params.mode = CalibMode::Calib_PA_Tower;
            if (m_selectedExtruderType != iExtruderTypeSeletion || m_selectedMethod != imethod || isempty) {
                if (m_selectedExtruderType == 0) { //近端
                    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));
                    m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.1));
                    m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.002));
                } else { //远端
                    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));
                    m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(1.0));
                    m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.02));
                }
            }
            m_cbPrintNum->SetValue(false);
            m_cbPrintNum->Enable(false);
            break;
    }

    if (m_selectedExtruderType == 1) {
        m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(1.0));
        
        if (m_params.mode == CalibMode::Calib_PA_Pattern) {
            m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.05));
        } else {
            m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.02));
        }
    }

    iExtruderTypeSeletion = m_selectedExtruderType;
    imethod               = m_selectedMethod;
}

void PA_Calibration_Dlg::on_start(wxCommandEvent& event) { 
    bool read_double = false;
    read_double = m_tiStartPA->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEndPA->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiPAStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);
    if (!read_double || m_params.start < 0 || m_params.step < EPSILON || m_params.end < m_params.start + m_params.step ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nStart PA: >= 0.0\nEnd PA: >= Start PA + PA step\nPA step: >= 0.001\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    switch (m_selectedMethod) {
        case 1:
            m_params.mode = CalibMode::Calib_PA_Line;
            break;
        case 2:
            m_params.mode = CalibMode::Calib_PA_Pattern;
            break;
        default:
            m_params.mode = CalibMode::Calib_PA_Tower;
    }

    const int pattern_count = static_cast<int>(std::ceil((m_params.end - m_params.start) / m_params.step)) + 1;
    if (m_params.mode == CalibMode::Calib_PA_Pattern && pattern_count > MAX_PA_PATTERN_COUNT) {
        MessageDialog msg_dlg(nullptr,
                              wxString::Format(_L("The V-shape mode supports up to %d patterns. Please reduce the PA range or increase the PA step."),
                                               MAX_PA_PATTERN_COUNT),
                              wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.print_numbers = m_cbPrintNum->GetValue();

    EndModal(wxID_OK);
    m_plater->calib_pa(m_params);


}
void PA_Calibration_Dlg::on_extruder_type_changed(wxCommandEvent& event) { 
    PA_Calibration_Dlg::reset_params();
    event.Skip(); 
}
void PA_Calibration_Dlg::on_method_changed(wxCommandEvent& event) { 
    PA_Calibration_Dlg::reset_params();
    event.Skip();
}

void PA_Calibration_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh(); 
    Fit();
}

void PA_Calibration_Dlg::on_show(wxShowEvent& event)
{
    PA_Calibration_Dlg::reset_params();
    event.Skip();
}

// Temp calib dlg
//
enum FILAMENT_TYPE : int
{
    tPLA = 0,
    tABS_ASA,
    tPETG,
    tTPU,
    tPA_CF,
    tPET_CF,
    tCustom
};

Temp_Calibration_Dlg::Temp_Calibration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Temperature calibration"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());

    auto* body = new wxBoxSizer(wxVERTICAL);
    auto* choices = new wxBoxSizer(wxHORIZONTAL);
    const std::array<wxString, 6> materials{_L("PLA"), _L("ABS"), _L("PETG"), _L("TPU"), _L("PA-CF"), _L("PET-CF")};
    for (int i = 0; i < static_cast<int>(materials.size()); ++i) {
        auto* radio = new StyledRadioButton(this, materials[i], i == tPLA ? wxRB_GROUP : 0);
        if (i == tPLA)
            radio->SetValue(true);
        else
            choices->Add(FromDIP(12), 0, 1);
        choices->Add(radio, 0, wxALIGN_CENTER_VERTICAL);
        radio->Bind(wxEVT_RADIOBUTTON, [this, i](wxCommandEvent&) { on_filament_type_changed(i); });
    }
    body->Add(calibration_section(this, _L("Filament type"), choices), 0, wxEXPAND | wxBOTTOM, FromDIP(16));

    auto* settings = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *settings, _L("Start temp: "), std::to_string(230), _L("\u2103"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiEnd = add_calibration_input(this, *settings, _L("End temp: "), std::to_string(190), _L("\u2103"));
    m_tiStep = add_calibration_input(this, *settings, _L("Temp step: "), wxString::FromDouble(5), _L("\u2103"));
    m_tiStep->Enable(false);
    m_tiBedTemp = add_calibration_input(this, *settings, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    body->Add(calibration_section(this, _L("Settings"), settings), 0, wxEXPAND);

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_options_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Temp_Calibration_Dlg::on_start, this);

    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();

    auto validate_text = [](TextInput* ti){
        unsigned long t = 0;
        if(!ti->GetTextCtrl()->GetValue().ToULong(&t))
            return;
        if(t> 350 || t < 170){
            MessageDialog msg_dlg(nullptr, wxString::Format(L"Supported range: 170%s - 350%s",_L("\u2103"),_L("\u2103")), wxEmptyString, wxICON_WARNING | wxOK);
            msg_dlg.ShowModal();
            if(t > 350)
                t = 350;
            else
                t = 170;
        }
        t = (t / 5) * 5;
        ti->GetTextCtrl()->SetValue(std::to_string(t));
    };

    m_tiStart->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [this, validate_text](wxFocusEvent& event) {
        validate_text(m_tiStart);
        event.Skip();
    });
    m_tiEnd->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [this, validate_text](wxFocusEvent& event) {
        validate_text(m_tiEnd);
        event.Skip();
    });
}

void Temp_Calibration_Dlg::on_start(wxCommandEvent& event) {
    bool read_long = false;
    unsigned long start=0,end=0,bed_temp=50;
    read_long = m_tiStart->GetTextCtrl()->GetValue().ToULong(&start);
    read_long = read_long && m_tiEnd->GetTextCtrl()->GetValue().ToULong(&end);
    read_long = read_long && m_tiBedTemp->GetTextCtrl()->GetValue().ToULong(&bed_temp);

    if (!read_long || start > 350 || end < 170 || end > (start - 5) || bed_temp > 200 || bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nStart temp: <= 350\nEnd temp: >= 170\nStart temp > End temp + 5\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }
    m_params.start = start;
    m_params.end = end;
    m_params.bed_temp = bed_temp;
    m_params.mode =CalibMode::Calib_Temp_Tower;

    auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
    ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
    if (bed_type_opt != nullptr) {
        m_params.bed_type = (BedType) bed_type_opt->getInt();
    }

    EndModal(wxID_OK);
    m_plater->calib_temp(m_params);


}

void Temp_Calibration_Dlg::on_filament_type_changed(int selection) {
    unsigned long start,end,bedtemp;
    switch(selection)
    {
        case tABS_ASA:
            start = 270;
            end = 230;
            bedtemp = 100;
            break;
        case tPETG:
            start = 250;
            end = 230;
            bedtemp = 70;
            break;
        case tTPU:
            start = 240;
            end = 210;
            bedtemp = 35;
            break;
        case tPA_CF:
            start = 320;
            end = 280;
            bedtemp = 100;
            break;
        case tPET_CF:
            start = 320;
            end = 280;
            bedtemp = 100;
            break;
        case tPLA:
        case tCustom:
            start = 230;
            end = 190;
            bedtemp = 50;
            break;
    }
    
    m_tiEnd->GetTextCtrl()->SetValue(std::to_string(end));
    m_tiStart->GetTextCtrl()->SetValue(std::to_string(start));
    m_tiBedTemp->GetTextCtrl()->SetValue(std::to_string(bedtemp));
}

void Temp_Calibration_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();

}


// MaxVolumetricSpeed_Test_Dlg
//

MaxVolumetricSpeed_Test_Dlg::MaxVolumetricSpeed_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Max volumetric speed test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());

    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start volumetric speed: "), std::to_string(5), _L("mm³/s"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiEnd = add_calibration_input(this, *body, _L("End volumetric speed: "), std::to_string(20), _L("mm³/s"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(0.5), _L("mm³/s"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &MaxVolumetricSpeed_Test_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &MaxVolumetricSpeed_Test_Dlg::on_show, this);

    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void MaxVolumetricSpeed_Test_Dlg::update_params() {

   m_bedTempValue  = 50;
    auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
   ConfigOption*  bed_type_opt = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
   if (bed_type_opt != nullptr) {
       BedType atype = (BedType) bed_type_opt->getInt();
       if ((BedType) bed_type_opt->getInt() == BedType::btPTE)
       {
           ConfigOptionInts* textured_plate_temp    = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
           if (textured_plate_temp && !textured_plate_temp->empty()) {
               m_bedTempValue = textured_plate_temp->values[0];
               m_params.bed_type = BedType::btPTE;
           }
       } 
       else if ((BedType) bed_type_opt->getInt() == BedType::btDEF)
       {
           ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
           if (customized_plate_temp && !customized_plate_temp->empty()) {
               m_bedTempValue = customized_plate_temp->values[0];
               m_params.bed_type = BedType::btDEF;
           }
       } 
       else if ((BedType) bed_type_opt->getInt() == BedType::btER) 
       {
           ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("epoxy_resin_plate_temp"));
           if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
               m_bedTempValue = epoxy_resin_plate_temp->values[0];
               m_params.bed_type = BedType::btER;
           }
       } 
       else
       {
           //BedType::btPEI
           ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
           if (hot_plate_temp && !hot_plate_temp->empty()) {
               m_bedTempValue = hot_plate_temp->values[0];
               m_params.bed_type = BedType::btPEI;
           }
       }
   }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}

void MaxVolumetricSpeed_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) || m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Vol_speed_Tower;
    EndModal(wxID_OK);
    m_plater->calib_max_vol_speed(m_params);


}

void MaxVolumetricSpeed_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();

}


void MaxVolumetricSpeed_Test_Dlg::on_show(wxShowEvent& event)
{
    update_params();
    event.Skip();
}

// VFA_Test_Dlg
//

VFA_Test_Dlg::VFA_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("VFA test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start speed: "), "40", _L("mm/s"));
    m_tiEnd = add_calibration_input(this, *body, _L("End speed: "), "200", _L("mm/s"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), "10", _L("mm/s"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), "50", _L("℃"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &VFA_Test_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &VFA_Test_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void VFA_Test_Dlg::on_show(wxShowEvent& event) { update_params(); }

void VFA_Test_Dlg::update_params()
{
    m_bedTempValue                    = 50;
    auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
    ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
    if (bed_type_opt != nullptr) {
        BedType atype = (BedType) bed_type_opt->getInt();
        if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
            ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
            if (textured_plate_temp && !textured_plate_temp->empty()) {
                m_bedTempValue    = textured_plate_temp->values[0];
                m_params.bed_type = BedType::btPTE;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
            ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
            if (customized_plate_temp && !customized_plate_temp->empty()) {
                m_bedTempValue    = customized_plate_temp->values[0];
                m_params.bed_type = BedType::btDEF;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
            ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("epoxy_resin_plate_temp"));
            if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                m_params.bed_type = BedType::btER;
            }
        } else {
            // BedType::btPEI
            ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
            if (hot_plate_temp && !hot_plate_temp->empty()) {
                m_bedTempValue    = hot_plate_temp->values[0];
                m_params.bed_type = BedType::btPEI;
            }
        }
    }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}



void VFA_Test_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);

    if (!read_double || m_params.start <= 10 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 10 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_VFA_Tower;

    EndModal(wxID_OK);
    m_plater->calib_VFA(m_params);

}

void VFA_Test_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}


// Retraction_Test_Dlg
//

Retraction_Test_Dlg::Retraction_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Retraction distance test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());

    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start retraction length: "), std::to_string(0), _L("mm"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiEnd = add_calibration_input(this, *body, _L("End retraction length: "), std::to_string(2), _L("mm"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(0.1), _L("mm/mm"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Retraction_Test_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Retraction_Test_Dlg::on_show, this);

    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Retraction_Test_Dlg::update_params() 
{
    // creality add bed temp
    m_bedTempValue                    = 50;
    auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
    ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
    if (bed_type_opt != nullptr) {
        BedType atype = (BedType) bed_type_opt->getInt();
        if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
            ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
            if (textured_plate_temp && !textured_plate_temp->empty()) {
                m_bedTempValue    = textured_plate_temp->values[0];
                m_params.bed_type = BedType::btPTE;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
            ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
            if (customized_plate_temp && !customized_plate_temp->empty()) {
                m_bedTempValue    = customized_plate_temp->values[0];
                m_params.bed_type = BedType::btDEF;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
            ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("epoxy_resin_plate_temp"));
            if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                m_params.bed_type = BedType::btER;
            }
        } else {
            // BedType::btPEI
            ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
            if (hot_plate_temp && !hot_plate_temp->empty()) {
                m_bedTempValue    = hot_plate_temp->values[0];
                m_params.bed_type = BedType::btPEI;
            }
        }
    }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}

void Retraction_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);

    if (!read_double || m_params.start < 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart >= 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Retraction_tower;

    EndModal(wxID_OK);
    m_plater->calib_retraction(m_params);


}

void Retraction_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();

}


void Retraction_Test_Dlg::on_show(wxShowEvent& event)
{
    update_params();
    event.Skip();
}

// Retraction_Speed_Dlg
//

Retraction_Speed_Dlg::Retraction_Speed_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Retraction speed test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());

    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start retraction speed: "), std::to_string(10), _L("mm/s"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiEnd = add_calibration_input(this, *body, _L("End retraction speed: "), std::to_string(80), _L("mm/s"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(5), _L("mm/s"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Retraction_Speed_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Retraction_Speed_Dlg::on_show, this);

    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Retraction_Speed_Dlg::on_show(wxShowEvent& event)
{
    update_params();
    event.Skip();
}

void Retraction_Speed_Dlg::update_params()
{
    // creality add bed temp
    m_bedTempValue                    = 50;
    auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
    ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
    if (bed_type_opt != nullptr) {
        BedType atype = (BedType) bed_type_opt->getInt();
        if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
            ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
            if (textured_plate_temp && !textured_plate_temp->empty()) {
                m_bedTempValue    = textured_plate_temp->values[0];
                m_params.bed_type = BedType::btPTE;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
            ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
            if (customized_plate_temp && !customized_plate_temp->empty()) {
                m_bedTempValue    = customized_plate_temp->values[0];
                m_params.bed_type = BedType::btDEF;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
            ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("epoxy_resin_plate_temp"));
            if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                m_params.bed_type = BedType::btER;
            }
        } else {
            // BedType::btPEI
            ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
            if (hot_plate_temp && !hot_plate_temp->empty()) {
                m_bedTempValue    = hot_plate_temp->values[0];
                m_params.bed_type = BedType::btPEI;
            }
        }
    }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}

void Retraction_Speed_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double      = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Retraction_tower_speed;
    EndModal(wxID_OK);
    m_plater->calib_retraction_speed(m_params);

}

void Retraction_Speed_Dlg::on_dpi_changed(const wxRect& suggested_rect)
{
    this->Refresh();
    Fit();
}


// Limit_Speed_Dlg
//

Limit_Speed_Dlg::Limit_Speed_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Limit speed test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start speed: "), std::to_string(50), _L("mm/s"));
    m_tiEnd = add_calibration_input(this, *body, _L("End speed: "), std::to_string(400), _L("mm/s"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(10), _L("mm/s"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    m_tiAccSpeed = add_calibration_input(this, *body, _L("Accelerated speed: "), wxString::FromDouble(5000), _L("mm/s²"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Limit_Speed_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Limit_Speed_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Limit_Speed_Dlg::on_show(wxShowEvent& event) { update_params(); }

void Limit_Speed_Dlg::update_params()
    {
    m_bedTempValue                    = 50;
        auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
        ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
        if (bed_type_opt != nullptr) {
            BedType atype = (BedType) bed_type_opt->getInt();
            if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
                ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
                if (textured_plate_temp && !textured_plate_temp->empty()) {
                    m_bedTempValue    = textured_plate_temp->values[0];
                    m_params.bed_type = BedType::btPTE;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
                ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
                if (customized_plate_temp && !customized_plate_temp->empty()) {
                    m_bedTempValue    = customized_plate_temp->values[0];
                    m_params.bed_type = BedType::btDEF;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
                ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(
                    filament_config->option("epoxy_resin_plate_temp"));
                if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                    m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                    m_params.bed_type = BedType::btER;
                }
            } else {
                // BedType::btPEI
                ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
                if (hot_plate_temp && !hot_plate_temp->empty()) {
                    m_bedTempValue    = hot_plate_temp->values[0];
                    m_params.bed_type = BedType::btPEI;
                }
            }
        }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}


void Limit_Speed_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double      = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);
    read_double      = read_double && m_tiAccSpeed->GetTextCtrl()->GetValue().ToDouble(&m_params.acc_speed);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Limit_Speed;
    EndModal(wxID_OK);
    m_plater->calib_limit_speed(m_params);
}

void Limit_Speed_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}


// Speed_Tower_Dlg
//

Speed_Tower_Dlg::Speed_Tower_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Speed tower test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start speed: "), std::to_string(40), _L("mm/s"));
    m_tiEnd = add_calibration_input(this, *body, _L("End speed: "), std::to_string(300), _L("mm/s"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(10), _L("mm/s"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Speed_Tower_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Speed_Tower_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Speed_Tower_Dlg::on_show(wxShowEvent& event) { update_params(); }

void Speed_Tower_Dlg::update_params() {
    m_bedTempValue                    = 50;
    auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
    ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
    if (bed_type_opt != nullptr) {
        BedType atype = (BedType) bed_type_opt->getInt();
        if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
            ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
            if (textured_plate_temp && !textured_plate_temp->empty()) {
                m_bedTempValue    = textured_plate_temp->values[0];
                m_params.bed_type = BedType::btPTE;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
            ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
            if (customized_plate_temp && !customized_plate_temp->empty()) {
                m_bedTempValue    = customized_plate_temp->values[0];
                m_params.bed_type = BedType::btDEF;
            }
        } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
            ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("epoxy_resin_plate_temp"));
            if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                m_params.bed_type = BedType::btER;
            }
        } else {
            // BedType::btPEI
            ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
            if (hot_plate_temp && !hot_plate_temp->empty()) {
                m_bedTempValue    = hot_plate_temp->values[0];
                m_params.bed_type = BedType::btPEI;
            }
        }
    }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}


void Speed_Tower_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double      = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);
    //read_double      = read_double && m_tiAccSpeed->GetTextCtrl()->GetValue().ToDouble(&m_params.acc_speed);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Speed_Tower;
    EndModal(wxID_OK);
    m_plater->calib_speed_tower(m_params);

}

void Speed_Tower_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}



// Jitter_Speed_Dlg
//

Jitter_Speed_Dlg::Jitter_Speed_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Jitter speed test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start speed: "), std::to_string(5), _L("mm/s"));
    m_tiEnd = add_calibration_input(this, *body, _L("End speed: "), std::to_string(15), _L("mm/s"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(1), _L("mm/s"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Jitter_Speed_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Jitter_Speed_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Jitter_Speed_Dlg::on_show(wxShowEvent& event) { update_params(); }

void Jitter_Speed_Dlg::update_params()
    {
    m_bedTempValue                    = 50;
        auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
        ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
        if (bed_type_opt != nullptr) {
            BedType atype = (BedType) bed_type_opt->getInt();
            if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
                ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
                if (textured_plate_temp && !textured_plate_temp->empty()) {
                    m_bedTempValue    = textured_plate_temp->values[0];
                    m_params.bed_type = BedType::btPTE;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
                ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
                if (customized_plate_temp && !customized_plate_temp->empty()) {
                    m_bedTempValue    = customized_plate_temp->values[0];
                    m_params.bed_type = BedType::btDEF;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
                ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(
                    filament_config->option("epoxy_resin_plate_temp"));
                if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                    m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                    m_params.bed_type = BedType::btER;
                }
            } else {
                // BedType::btPEI
                ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
                if (hot_plate_temp && !hot_plate_temp->empty()) {
                    m_bedTempValue    = hot_plate_temp->values[0];
                    m_params.bed_type = BedType::btPEI;
                }
            }
        }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}


void Jitter_Speed_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double      = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);
    // read_double      = read_double && m_tiAccSpeed->GetTextCtrl()->GetValue().ToDouble(&m_params.acc_speed);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_X_Y_Jerk;
    EndModal(wxID_OK);
    m_plater->calib_jitter_speed(m_params);

}

void Jitter_Speed_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}


// Fan_Speed_Dlg
//

Fan_Speed_Dlg::Fan_Speed_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Fan speed test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start speed: "), std::to_string(0), _L("%"));
    m_tiEnd = add_calibration_input(this, *body, _L("End speed: "), std::to_string(100), _L("%"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(10), _L("%"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Fan_Speed_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Fan_Speed_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Fan_Speed_Dlg::on_show(wxShowEvent& event) { update_params(); }

void Fan_Speed_Dlg::update_params()
    {
    m_bedTempValue                    = 50;
        auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
        ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
        if (bed_type_opt != nullptr) {
            BedType atype = (BedType) bed_type_opt->getInt();
            if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
                ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
                if (textured_plate_temp && !textured_plate_temp->empty()) {
                    m_bedTempValue    = textured_plate_temp->values[0];
                    m_params.bed_type = BedType::btPTE;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
                ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
                if (customized_plate_temp && !customized_plate_temp->empty()) {
                    m_bedTempValue    = customized_plate_temp->values[0];
                    m_params.bed_type = BedType::btDEF;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
                ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(
                    filament_config->option("epoxy_resin_plate_temp"));
                if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                    m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                    m_params.bed_type = BedType::btER;
                }
            } else {
                // BedType::btPEI
                ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
                if (hot_plate_temp && !hot_plate_temp->empty()) {
                    m_bedTempValue    = hot_plate_temp->values[0];
                    m_params.bed_type = BedType::btPEI;
                }
            }
        }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}



void Fan_Speed_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double      = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);
    // read_double      = read_double && m_tiAccSpeed->GetTextCtrl()->GetValue().ToDouble(&m_params.acc_speed);

    if (!read_double || m_params.start < 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) || 
        m_params.end >100 || m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart >= 0 \nstep > 0\nend >= start + step\nend <= 100\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Fan_Speed;
    EndModal(wxID_OK);
    m_plater->calib_fan_speed(m_params);

}

void Fan_Speed_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}



// Limit_Acceleration_Dlg
//

Limit_Acceleration_Dlg::Limit_Acceleration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Limit acceleration test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start acceleration: "), std::to_string(500), _L("mm/s²"));
    m_tiEnd = add_calibration_input(this, *body, _L("End acceleration: "), std::to_string(30000), _L("mm/s²"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(1000), _L("mm/s²"));
    m_tiSpeed = add_calibration_input(this, *body, _L("print speed: "), wxString::FromDouble(300), _L("mm/s"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Limit_Acceleration_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Limit_Acceleration_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Limit_Acceleration_Dlg::on_show(wxShowEvent& event) { update_params(); }

void Limit_Acceleration_Dlg::update_params()
    {
    m_bedTempValue                    = 50;
        auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
        ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
        if (bed_type_opt != nullptr) {
            BedType atype = (BedType) bed_type_opt->getInt();
            if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
                ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
                if (textured_plate_temp && !textured_plate_temp->empty()) {
                    m_bedTempValue    = textured_plate_temp->values[0];
                    m_params.bed_type = BedType::btPTE;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
                ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
                if (customized_plate_temp && !customized_plate_temp->empty()) {
                    m_bedTempValue    = customized_plate_temp->values[0];
                    m_params.bed_type = BedType::btDEF;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
                ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(
                    filament_config->option("epoxy_resin_plate_temp"));
                if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                    m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                    m_params.bed_type = BedType::btER;
                }
            } else {
                // BedType::btPEI
                ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
                if (hot_plate_temp && !hot_plate_temp->empty()) {
                    m_bedTempValue    = hot_plate_temp->values[0];
                    m_params.bed_type = BedType::btPEI;
                }
            }
        }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}

void Limit_Acceleration_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double      = read_double && m_tiSpeed->GetTextCtrl()->GetValue().ToDouble(&m_params.print_speed);
    read_double      = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Limit_Acceleration;
    EndModal(wxID_OK);
    m_plater->calib_limit_acc(m_params);

}

void Limit_Acceleration_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}



// Acceleration_Tower_Dlg
//

Acceleration_Tower_Dlg::Acceleration_Tower_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Acceleration tower test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start acceleration: "), std::to_string(1000), _L("mm/s²"));
    m_tiEnd = add_calibration_input(this, *body, _L("End acceleration: "), std::to_string(12000), _L("mm/s²"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(1000), _L("mm/s²"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Acceleration_Tower_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Acceleration_Tower_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Acceleration_Tower_Dlg::on_show(wxShowEvent& event) { update_params(); }

void Acceleration_Tower_Dlg::update_params()
    {
    m_bedTempValue                    = 50;
        auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
        ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
        if (bed_type_opt != nullptr) {
            BedType atype = (BedType) bed_type_opt->getInt();
            if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
                ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
                if (textured_plate_temp && !textured_plate_temp->empty()) {
                    m_bedTempValue    = textured_plate_temp->values[0];
                    m_params.bed_type = BedType::btPTE;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
                ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
                if (customized_plate_temp && !customized_plate_temp->empty()) {
                    m_bedTempValue    = customized_plate_temp->values[0];
                    m_params.bed_type = BedType::btDEF;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
                ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(
                    filament_config->option("epoxy_resin_plate_temp"));
                if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                    m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                    m_params.bed_type = BedType::btER;
                }
            } else {
                // BedType::btPEI
                ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
                if (hot_plate_temp && !hot_plate_temp->empty()) {
                    m_bedTempValue    = hot_plate_temp->values[0];
                    m_params.bed_type = BedType::btPEI;
                }
            }
        }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}




void Acceleration_Tower_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    //read_double      = read_double && m_tiSpeed->GetTextCtrl()->GetValue().ToDouble(&m_params.print_speed);
    read_double      = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0 \nstep > 0\nend >= start + step\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Acceleration_Tower;
    EndModal(wxID_OK);
    m_plater->calib_acc_tower(m_params);

}

void Acceleration_Tower_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}






// Dec_Acceleration_Dlg
//

Dec_Acceleration_Dlg::Dec_Acceleration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Dec Acceleration test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_tiStart = add_calibration_input(this, *body, _L("Start acceleration: "), std::to_string(100), _L("%"));
    m_tiEnd = add_calibration_input(this, *body, _L("End acceleration: "), std::to_string(10), _L("%"));
    m_tiStep = add_calibration_input(this, *body, _L("step: "), wxString::FromDouble(10), _L("%"));
    m_tiHstep = add_calibration_input(this, *body, _L("high step: "), wxString::FromDouble(10), _L("mm"));
    m_tiBedTemp = add_calibration_input(this, *body, _L("Hot Plate Template: "), wxString::FromDouble(50), _L("℃"));
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btnStart = add_calibration_footer(this, *layout, body, calibration_form_width, _L("OK"));
    m_btnStart->Bind(wxEVT_BUTTON, &Dec_Acceleration_Dlg::on_start, this);
    Bind(wxEVT_SHOW, &Dec_Acceleration_Dlg::on_show, this);
    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

void Dec_Acceleration_Dlg::on_show(wxShowEvent& event) { update_params(); }

void Dec_Acceleration_Dlg::update_params()
    {
    m_bedTempValue                    = 50;
        auto          filament_config = &wxGetApp().preset_bundle->filaments.get_edited_preset().config;
        ConfigOption* bed_type_opt    = wxGetApp().preset_bundle->project_config.option("curr_bed_type");
        if (bed_type_opt != nullptr) {
            BedType atype = (BedType) bed_type_opt->getInt();
            if ((BedType) bed_type_opt->getInt() == BedType::btPTE) {
                ConfigOptionInts* textured_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("textured_plate_temp"));
                if (textured_plate_temp && !textured_plate_temp->empty()) {
                    m_bedTempValue    = textured_plate_temp->values[0];
                    m_params.bed_type = BedType::btPTE;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btDEF) {
                ConfigOptionInts* customized_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("customized_plate_temp"));
                if (customized_plate_temp && !customized_plate_temp->empty()) {
                    m_bedTempValue    = customized_plate_temp->values[0];
                    m_params.bed_type = BedType::btDEF;
                }
            } else if ((BedType) bed_type_opt->getInt() == BedType::btER) {
                ConfigOptionInts* epoxy_resin_plate_temp = dynamic_cast<ConfigOptionInts*>(
                    filament_config->option("epoxy_resin_plate_temp"));
                if (epoxy_resin_plate_temp && !epoxy_resin_plate_temp->empty()) {
                    m_bedTempValue    = epoxy_resin_plate_temp->values[0];
                    m_params.bed_type = BedType::btER;
                }
            } else {
                // BedType::btPEI
                ConfigOptionInts* hot_plate_temp = dynamic_cast<ConfigOptionInts*>(filament_config->option("hot_plate_temp"));
                if (hot_plate_temp && !hot_plate_temp->empty()) {
                    m_bedTempValue    = hot_plate_temp->values[0];
                    m_params.bed_type = BedType::btPEI;
                }
            }
        }
    m_tiBedTemp->GetTextCtrl()->SetValue(wxString::FromDouble(m_bedTempValue));
}

void Dec_Acceleration_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double      = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double      = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double      = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    read_double      = read_double && m_tiHstep->GetTextCtrl()->GetValue().ToDouble(&m_params.high_step);
    read_double = read_double && m_tiBedTemp->GetTextCtrl()->GetValue().ToDouble(&m_params.bed_temp);

    if (!read_double || m_params.start > 100 || m_params.end <= 0 || m_params.step <= 0 || m_params.start < (m_params.end + m_params.step) ||
        m_params.bed_temp > 200 || m_params.bed_temp < 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nend > 0 \nstep > 0\nstart >= end + step\nstart<=100\nbed temp: >= 1\nbed temp: <= 200"), wxEmptyString,
                              wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Accel2Decel;
    EndModal(wxID_OK);
    m_plater->calib_dec_acc(m_params);

}

void Dec_Acceleration_Dlg::on_dpi_changed(const wxRect&)
{
    refresh_calibration_theme(*this);
    RefreshDialogChrome();
    Fit();
}




// High_Flowrate_Dlg
//

High_Flowrate_Dlg::High_Flowrate_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, wxID_ANY, _L("Pass 2"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());
    SetBackgroundColour(DialogStyle::Surface());

    wxSize btnSize = wxSize(FromDIP(144), FromDIP(115));
    m_btn0         = new ImgBtn(this, wxEmptyString, "calib_-20", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn1         = new ImgBtn(this, wxEmptyString, "calib_-15", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn2         = new ImgBtn(this, wxEmptyString, "calib_-10", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn3         = new ImgBtn(this, wxEmptyString, "calib_-5", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn4         = new ImgBtn(this, wxEmptyString, "calib_0", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn5         = new ImgBtn(this, wxEmptyString, "calib_5", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn6         = new ImgBtn(this, wxEmptyString, "calib_10", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn7         = new ImgBtn(this, wxEmptyString, "calib_15", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);
    m_btn8         = new ImgBtn(this, wxEmptyString, "calib_20", wxDefaultPosition, btnSize, wxTE_PROCESS_ENTER);

    m_option_buttons = {m_btn0, m_btn1, m_btn2, m_btn3, m_btn4, m_btn5, m_btn6, m_btn7, m_btn8};

    for (size_t i = 0; i < m_option_buttons.size(); ++i) {
        m_option_buttons[i]->Bind(wxEVT_LEFT_UP, [this, i](wxMouseEvent& e) {
            if (wxRect(wxPoint(0, 0), m_option_buttons[i]->GetClientSize()).Contains(e.GetPosition()))
                set_selected_option(static_cast<int>(i));
            e.Skip();
        });
    }

    wxString info_str      = _L("Choose the one with the best coarse tuning");
    auto     info_str_size = wxWindow::GetTextExtent(info_str);
    auto     wx_info       = new wxStaticText(this, wxID_ANY, info_str, wxDefaultPosition, info_str_size, wxALIGN_LEFT);

    wxButton* svgButton = new wxButton(this, wxID_HIGHEST + 3, "", wxDefaultPosition, wxSize(FromDIP(18), FromDIP(18)), wxBORDER_NONE);
    svgButton->SetBackgroundColour(this->GetBackgroundColour());

    wxBitmap qImg = create_scaled_bitmap3("cali_page_caption_help", this, FromDIP(25), wxSize(FromDIP(25), FromDIP(25)));
    svgButton->SetBitmap(qImg);
    svgButton->Bind(wxEVT_BUTTON, [](wxCommandEvent&) {
        wxLaunchDefaultBrowser("https://wiki.creality.com/zh/software/update-released/Basic-introduction/calibration-tutorial");
    });

    auto* body = new wxBoxSizer(wxVERTICAL);
    auto topSizer = new wxBoxSizer(wxHORIZONTAL);
    topSizer->Add(wx_info, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    topSizer->Add(svgButton, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    body->Add(topSizer, 0, wxALIGN_CENTRE_HORIZONTAL);

    wxGridSizer* gridSizer = new wxGridSizer(3, 3, FromDIP(6), FromDIP(17));
    gridSizer->Add(m_btn8, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn7, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn6, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn5, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn4, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn3, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn0, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn1, 0, wxALIGN_CENTER, FromDIP(5));
    gridSizer->Add(m_btn2, 0, wxALIGN_CENTER, FromDIP(5));

    body->Add(gridSizer, 0, wxTOP | wxALIGN_CENTRE_HORIZONTAL, FromDIP(16));

    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* okButton = add_calibration_footer(this, *layout, body, calibration_options_width, _L("Confirm"), true);
    okButton->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        m_plater->calib_flowrate(2, m_CurrentValue);
        EndModal(wxID_OK);
    });
    set_selected_option(0);

    apply_calibration_theme(*this);
    SetSizer(layout);
    Fit();
}

High_Flowrate_Dlg::~High_Flowrate_Dlg()
{
}

void High_Flowrate_Dlg::set_selected_option(int index)
{
    static constexpr std::array<float, 9> option_values = {0.8f, 0.85f, 0.9f, 0.95f, 1.0f, 1.05f, 1.1f, 1.15f, 1.2f};

    if (index < 0 || index >= static_cast<int>(m_option_buttons.size()))
        return;

    m_selected_index = index;
    m_CurrentValue   = option_values[static_cast<size_t>(index)];

    for (size_t i = 0; i < m_option_buttons.size(); ++i) {
        if (m_option_buttons[i] != nullptr)
            m_option_buttons[i]->SetSelected(static_cast<int>(i) == m_selected_index);
    }
}

void High_Flowrate_Dlg::on_dpi_changed(const wxRect& suggested_rect)
{
    this->Refresh();
    Fit();
}

XY_Offset_Calibration_Dlg::XY_Offset_Calibration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : StyledDialog(parent, id, _L("Multi-toolhead XY Offset Test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_plater(plater)
{
    SetFont(wxGetApp().normal_font());

    auto* body = new wxFlexGridSizer(3, FromDIP(8), FromDIP(12));
    body->AddGrowableCol(0);
    auto add_row = [this, body](const wxString& label, ComboBox*& combo, const wxString* items,
                               size_t item_count, const wxString& unit, int selection) {
        auto* text = new wxStaticText(this, wxID_ANY, label);
        body->Add(text, 0, wxALIGN_CENTER_VERTICAL);

        combo = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, FromDIP(wxSize(120, 28)),
                             0, nullptr, wxCB_READONLY);
        for (size_t i = 0; i < item_count; ++i)
            combo->Append(items[i]);
        combo->SetSelection(selection);
        body->Add(combo, 0, wxALIGN_CENTER_VERTICAL);

        auto* unit_text = new wxStaticText(this, wxID_ANY, unit);
        body->Add(unit_text, 0, wxALIGN_CENTER_VERTICAL);
    };

    const wxString toolhead_choices[] = { "4", "6" };
    const wxString nozzle_choices[]   = { "0.4" };
    const wxString step_choices[]     = { "0.05", "0.1", "0.2" };
    add_row(_L("Toolhead count"), m_cb_toolhead_count, toolhead_choices, std::size(toolhead_choices), _L("pcs"), 0);
    add_row(_L("Nozzle diameter"), m_cb_nozzle_diameter, nozzle_choices, std::size(nozzle_choices), _L("mm"), 0);
    add_row(_L("Measurement step"), m_cb_step, step_choices, std::size(step_choices), _L("mm"), 1);

    auto* layout = new wxBoxSizer(wxVERTICAL);
    m_btn_confirm = add_calibration_footer(this, *layout, body, calibration_form_width, _L("Confirm"));
    m_btn_confirm->Bind(wxEVT_BUTTON, &XY_Offset_Calibration_Dlg::on_confirm, this);

    apply_calibration_theme(*this);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Fit();
}

XY_Offset_Calibration_Dlg::~XY_Offset_Calibration_Dlg() {}

void XY_Offset_Calibration_Dlg::on_dpi_changed(const wxRect& suggested_rect)
{
    this->Refresh();
    Fit();
}

void XY_Offset_Calibration_Dlg::on_confirm(wxCommandEvent& event)
{
    wxString toolhead_value = wxEmptyString;
    if (m_cb_toolhead_count) {
        toolhead_value = m_cb_toolhead_count->GetValue();
    }

    wxString nozzle_value = wxEmptyString;
    if (m_cb_nozzle_diameter) {
        nozzle_value = m_cb_nozzle_diameter->GetValue();
    }

    wxString step_value = wxEmptyString;
    if (m_cb_step) {
        step_value = m_cb_step->GetValue();
    }

    long   toolhead_count  = 0;
    double nozzle_diameter = 0.0;
    double step            = 0.0;

    if (!toolhead_value.empty() && toolhead_value.ToLong(&toolhead_count))
        m_toolhead_count = static_cast<int>(toolhead_count);
    if (!nozzle_value.empty() && nozzle_value.ToDouble(&nozzle_diameter))
        m_nozzle_diameter = nozzle_diameter;
    if (!step_value.empty() && step_value.ToDouble(&step))
        m_step = step;

    if (!m_plater || toolhead_value.empty() || nozzle_value.empty() || step_value.empty()) {
        EndModal(wxID_OK);
        return;
    }

    wxString gcode_path = from_u8(Slic3r::resources_dir()) +wxString::Format("/calib/xy_offset/%s-%s-%s.gcode", toolhead_value, nozzle_value, step_value);
    if (!wxFileExists(gcode_path)) {
        MessageDialog msg_dlg(this, wxString::Format(_L("G-code file not found:\n%s"), gcode_path),wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    EndModal(wxID_OK);
    m_plater->load_gcode(gcode_path);
}

}} // namespace Slic3r::GUI
