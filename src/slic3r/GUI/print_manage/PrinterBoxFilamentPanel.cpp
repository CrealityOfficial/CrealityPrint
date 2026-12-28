#include "PrinterBoxFilamentPanel.hpp"
#include "slic3r/GUI/print_manage/Utils.hpp"
#include "slic3r/GUI/print_manage/Utils.hpp"
#include "slic3r/GUI/print_manage/data/DataCenter.hpp"
#include "slic3r/GUI/wxExtensions.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/FilamentPanel.h"
#include <cassert>
#include <exception>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/colour.h>
#include <wx/graphics.h>
#include <memory>
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/MainFrame.hpp"

namespace RemotePrint {

namespace {

struct CfsSlotColours {
    wxColour top;
    wxColour bottom;
    wxColour border;
};

CfsSlotColours cfs_slot_colours(const wxColour& filament)
{
    static const CfsSlotColours design_colours[] = {
        {wxColour("#EF4246"), wxColour("#BF1D27"), wxColour("#FF7B7E")},
        {wxColour("#1148E2"), wxColour("#062AAA"), wxColour("#3B74FF")},
        {wxColour("#15B1C0"), wxColour("#15B1C0"), wxColour(255, 255, 255, 102)},
        {wxColour("#9215C0"), wxColour("#9215C0"), wxColour("#D257FF")}
    };
    // Match the material colour regardless of which slot it occupies.
    for (const auto& colours : design_colours)
        if (filament == colours.top || filament == colours.bottom)
            return colours;

    // Keep the device colour at the top and derive a subtle shade for other colours.
    const auto shade = [](int channel) { return (84 * channel + 50) / 100; };
    return {filament, wxColour(shade(filament.Red()), shade(filament.Green()), shade(filament.Blue())),
            wxColour(255, 255, 255, 102)};
}

} // namespace

OneFilamentColorItem::OneFilamentColorItem(wxWindow* parent, const wxSize& size)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, size)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Bind(wxEVT_PAINT, &OneFilamentColorItem::OnPaint, this);
    m_bmpNoColour = ScalableBitmap(this, "null_colour", bitmap_px_cnt(18, this));
}

OneFilamentColorItem::~OneFilamentColorItem()
{
    // Any necessary cleanup code here
}

void OneFilamentColorItem::set_sync_state(bool bSync)
{
    m_sync = bSync;
}

void OneFilamentColorItem::set_is_ext(bool is_ext)
{
    m_is_ext = is_ext;
}

void OneFilamentColorItem::setOriginMaterial(const DM::Material& material_info) { m_originMaterial = material_info; }

void OneFilamentColorItem::SetColor(const wxColour& color)
{
    m_bk_color = color;
    if (color == wxNullColour) {
        m_bk_color = wxColour("#FFFFFF");
        m_bMaterialNoColour = true;
    } else {
        m_bMaterialNoColour = false;
    }
    Refresh(); // Trigger a repaint
}

wxColour OneFilamentColorItem::GetColor()
{
    return m_bk_color;
}

void OneFilamentColorItem::update_item_info_by_material(int box_id, const DM::Material& material_info, int box_type)
{
    m_box_id  = box_id;
    m_bk_color = RemotePrint::Utils::hex_string_to_wxcolour(material_info.color);
    char index_char    = 'A' + (material_info.material_id % 4); // Calculate the letter part (A, B, C, D)
    if(m_is_ext)
    {
        m_material_index_info = "EXT";
    }
    else 
    {
        if(m_sync)
        {
            m_material_index_info = wxString::Format("%d%c", m_box_id, index_char);
            if (box_type == 2) 
            {
                m_material_index_info = "";
            }
        }
        else 
        {
            if (m_originMaterial.state == 1)
                if (m_originMaterial.editStatus == 0) {
                    m_material_index_info = "/";
                } else {
                    m_material_index_info = "?";
                }
            else
                m_material_index_info = "/";
        }
        
    }
    
}

// draw one color rectangle and text "1A" or "1B" or "1C" or "1D" over this rectangle
void OneFilamentColorItem::OnPaint(wxPaintEvent&)
{
    wxAutoBufferedPaintDC dc(this);
    const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
    if (!Slic3r::GUI::paint_settings_panel_background(dc, *this)) {
        wxColour backdrop = GetParent()->GetBackgroundColour();
        for (wxWindow* parent = GetParent(); parent && !parent->IsTopLevel(); parent = parent->GetParent()) {
            if (parent->GetName() == "right_settings_material_body") {
                backdrop = Slic3r::GUI::settings_panel_background(parent, *wxWHITE);
                break;
            }
        }
        dc.SetBackground(wxBrush(backdrop));
        dc.Clear();
    }

    const bool styled_ext = dark && m_is_ext;
    const bool show_unknown_pattern = m_bMaterialNoColour && !styled_ext;
    const wxColour fill = styled_ext && m_bMaterialNoColour ? wxColour("#3B414A") :
        m_bk_color.IsOk() ? m_bk_color : wxColour(75, 75, 75);
    const bool coloured_cfs = m_sync && !m_is_ext && !m_bMaterialNoColour;
    const CfsSlotColours colours = coloured_cfs ? cfs_slot_colours(fill) : CfsSlotColours{fill, fill, wxNullColour};
    const wxColour border = !dark && fill == *wxWHITE ? wxColour("#D0D4DE") : colours.border;
    const wxBrush brush = show_unknown_pattern ? wxBrush(m_bmpNoColour.bmp()) : wxBrush(colours.top);
    const int stroke = FromDIP(1);
    const wxPen pen = border.IsOk() ? wxPen(border, stroke) : *wxTRANSPARENT_PEN;
    const wxSize size = GetClientSize();
    const wxRect face(m_border_width, m_border_width,
                      size.x - 2 * m_border_width, size.y - 2 * m_border_width);
    if (!face.IsEmpty()) {
        if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(dc)}) {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            if (colours.top == colours.bottom)
                gc->SetBrush(brush);
            else
                gc->SetBrush(gc->CreateLinearGradientBrush(0, face.y, 0, face.y + face.height, colours.top, colours.bottom));

            const double radius = FromDIP(4);
            const double inset = border.IsOk() ? stroke * 0.5 : 0.0;
            gc->SetPen(pen);
            gc->DrawRoundedRectangle(face.x + inset, face.y + inset,
                                     face.width - 2 * inset, face.height - 2 * inset, radius - inset);
            if (styled_ext) {
                const double blur = FromDIP(23);
                // Approximate the blurred white inset by fading inwards from each edge.
                // A centred blur places half of the 10% opacity at a straight edge.
                const wxColour clear_white(255, 255, 255, 0);
                wxGraphicsGradientStops glow(wxColour(255, 255, 255, 13), clear_white);
                glow.Add(wxColour(255, 255, 255, 4), 0.5);
                const auto draw_glow = [&](double x1, double y1, double x2, double y2) {
                    gc->SetBrush(gc->CreateLinearGradientBrush(x1, y1, x2, y2, glow));
                    gc->DrawRoundedRectangle(face.x, face.y, face.width, face.height, radius);
                };
                const int right = face.x + face.width;
                const int bottom = face.y + face.height;
                draw_glow(face.x, 0, face.x + blur, 0);
                draw_glow(right, 0, right - blur, 0);
                draw_glow(0, face.y, 0, face.y + blur);
                draw_glow(0, bottom, 0, bottom - blur);
            }
        } else {
            dc.SetBrush(brush);
            dc.SetPen(pen);
            dc.DrawRoundedRectangle(face, FromDIP(4));
        }
    }

    const int brightness = (299 * (colours.top.Red() + colours.bottom.Red()) +
                            587 * (colours.top.Green() + colours.bottom.Green()) +
                            114 * (colours.top.Blue() + colours.bottom.Blue())) / 2000;
    const bool dark_text = coloured_cfs || styled_ext ? brightness >= 145 : RemotePrint::Utils::should_dark(fill);
    dc.SetTextForeground(dark_text ? *wxBLACK : *wxWHITE);
    dc.SetFont(Label::Body_12);
    const wxString text = show_unknown_pattern ? wxString("?") : m_material_index_info;
    const wxSize text_size = dc.GetTextExtent(text);
    dc.DrawText(text, (size.x - text_size.x) / 2, (size.y - text_size.y) / 2);
}


OneBoxFilamentColorItem::OneBoxFilamentColorItem(wxWindow* parent, const wxSize& size)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, size)
{
	m_box_sizer = new wxBoxSizer(wxHORIZONTAL);
	this->SetSizer(m_box_sizer);
	m_box_sizer->AddSpacer(FromDIP(8));

    m_bk_color = wxColour(75, 75, 77);

    // SetBackgroundStyle(wxBG_STYLE_PAINT); // 使得双缓冲绘图生效
    Bind(wxEVT_PAINT, &OneBoxFilamentColorItem::OnPaint, this);
    Slic3r::GUI::bind_settings_panel_background(*this);
}

OneBoxFilamentColorItem::~OneBoxFilamentColorItem()
{
    for (auto item : m_filament_color_items) {
        delete item;
    }
    m_filament_color_items.clear();

    if (m_ext_filament_item) {
        delete m_ext_filament_item;
        m_ext_filament_item = nullptr;
    }
}

void OneBoxFilamentColorItem::update_ui_item_info_by_material_box_info(const DM::MaterialBox& material_box_info, const std::string cfsName)
{
    m_box_id = material_box_info.box_id;
    

    for (auto& item : m_filament_color_items) {
        item->Destroy();
    }
    m_filament_color_items.clear();

    bool has_exact_material = false;
    int material_id = 0;
    if (0 == material_box_info.box_type) {  // normal multi-color box

        m_cfs_index_info = cfsName == "RACK030" ? _L("EXT")
                                                  : wxString::Format("CFS%d", m_box_id); // CFS1, CFS2, CFS3, CFS4
        wxStaticText* cfs_label = new wxStaticText(this, wxID_ANY, m_cfs_index_info);
        m_cfs_label             = cfs_label;
        cfs_label->SetFont(Label::Body_12);
        if (Slic3r::GUI::wxGetApp().dark_mode())
            cfs_label->SetForegroundColour(wxColour("#FFFFFF"));
        else
            cfs_label->SetForegroundColour(wxColour("#000000"));
        //m_box_sizer->AddSpacer(FromDIP(8));
        m_box_sizer->Add(cfs_label, 0, wxALIGN_CENTRE_VERTICAL);

        for (int i = 0; i < 4; i++) {
            material_id                         = i;
            OneFilamentColorItem* filament_item = new OneFilamentColorItem(this, FromDIP(wxSize(32, 24)));
            assert(filament_item);
            if (material_box_info.materials.size() > i)
                filament_item->setOriginMaterial(material_box_info.materials[i]);

            // check whether the array has the exact material
            has_exact_material = false;
            for (const auto& material : material_box_info.materials)
            {
                if (material.material_id == material_id && material_box_info.box_type == 0 && !material.color.empty())
                {
                    filament_item->set_sync_state(true);
                    filament_item->set_is_ext(false);
                    filament_item->update_item_info_by_material(material_box_info.box_id, material);
                    has_exact_material = true;
                    break;
                }
            }

            if (!has_exact_material) {
                DM::Material tmp_material;
                tmp_material.material_id = material_id;
                tmp_material.color      = "#808080"; // grey
                filament_item->set_sync_state(false);
                filament_item->set_is_ext(false);
                filament_item->update_item_info_by_material(material_box_info.box_id, tmp_material);
            }

            m_filament_color_items.push_back(filament_item);
            m_box_sizer->Add(filament_item, 0, wxALIGN_CENTRE_VERTICAL | wxLEFT, FromDIP(4));
        }

    } 
    else if (1 == material_box_info.box_type && (cfsName!= "MF049")) // extra box
    {
        m_cfs_index_info = _L("EXT");
        // if(material_box_info.materials.size() > 0 && material_box_info.materials[0].color.empty())
        // {
        //     m_cfs_index_info = "?";
        // }

        wxStaticText* cfs_label = new wxStaticText(this, wxID_ANY, m_cfs_index_info);
        m_cfs_label             = cfs_label;
        if (Slic3r::GUI::wxGetApp().dark_mode())
            cfs_label->SetForegroundColour(wxColour("#FFFFFF"));
        else 
            cfs_label->SetForegroundColour(wxColour("#000000"));
        cfs_label->SetFont(Label::Body_12);
        m_box_sizer->Add(cfs_label, 0, wxALIGN_CENTRE_VERTICAL);

        for (const auto& material : material_box_info.materials) {
            OneFilamentColorItem* filament_item = new OneFilamentColorItem(this, FromDIP(wxSize(144, 24)));
            assert(filament_item);
            filament_item->set_sync_state(true);
            filament_item->set_is_ext(true);
            filament_item->update_item_info_by_material(material_box_info.box_id, material);

            // 检查 m_cfs_index_info 的值，并设置背景色
            if(material.color.empty()) {
                filament_item->SetColor(wxNullColour);
            }

            m_filament_color_items.push_back(filament_item);
            m_box_sizer->Add(filament_item, 0, wxALIGN_CENTRE_VERTICAL | wxLEFT, FromDIP(4));
        }
    } 
    else if (2 == material_box_info.box_type) // cfs-mini
    {
        m_cfs_index_info        = wxString::Format("CFS");
        wxStaticText* cfs_label = new wxStaticText(this, wxID_ANY, m_cfs_index_info);
        m_cfs_label             = cfs_label;
        cfs_label->SetFont(Label::Body_12);
        if (Slic3r::GUI::wxGetApp().dark_mode())
            cfs_label->SetForegroundColour(wxColour("#FFFFFF"));
        else
            cfs_label->SetForegroundColour(wxColour("#000000"));
        // m_box_sizer->AddSpacer(FromDIP(8));
        m_box_sizer->Add(cfs_label, 0, wxALIGN_CENTRE_VERTICAL);
        m_box_sizer->AddSpacer(FromDIP(8));

        OneFilamentColorItem* filament_item = new OneFilamentColorItem(this, FromDIP(wxSize(32, 24)));
        assert(filament_item);
        if (material_box_info.materials.size() > 0)
            filament_item->setOriginMaterial(material_box_info.materials[0]);

        // check whether the array has the exact material
        has_exact_material = false;
        for (const auto& material : material_box_info.materials) {
            if (material.material_id == 0 && material_box_info.box_type == 2 && !material.color.empty()) {
                filament_item->set_sync_state(true);
                filament_item->set_is_ext(false);
                filament_item->update_item_info_by_material(material_box_info.box_id, material, 2);
                has_exact_material = true;
                break;
            }
        }

        if (!has_exact_material) {
            DM::Material tmp_material;
            tmp_material.material_id = 0;
            tmp_material.color       = "#808080"; // grey
            filament_item->set_sync_state(false);
            filament_item->set_is_ext(false);
            filament_item->update_item_info_by_material(material_box_info.box_id, tmp_material);
        }

        m_filament_color_items.push_back(filament_item);
        m_box_sizer->Add(filament_item, 0, wxALIGN_CENTRE_VERTICAL);
        m_box_sizer->AddSpacer(FromDIP(30));
        m_box_sizer->Layout();
    }

    // 重新布局面板
    Layout();
    Refresh();
}

/// draw a text : CFS1, or CFS2, or CFS3, or CFS4, and then on the right draw 4(or less) OneFilamentColorItem, between them has some space
void OneBoxFilamentColorItem::OnPaint(wxPaintEvent& event)
{
    if (m_cfs_label != nullptr) {
        if (Slic3r::GUI::wxGetApp().dark_mode())
            m_cfs_label->SetForegroundColour(wxColour("#FFFFFF"));
        else
            m_cfs_label->SetForegroundColour(wxColour("#000000"));
    }
}


PrinterBoxFilamentPanel::PrinterBoxFilamentPanel(wxWindow* parent, wxWindowID winid, const wxPoint& pos, const wxSize& size)
    : wxPanel(parent, winid, pos, size)
{
    // Create a horizontal sizer for the entire layout
    wxBoxSizer* main_sizer = new wxBoxSizer(wxHORIZONTAL);

    // Create the vertical sizer for the filament items
    m_sizer = new wxWrapSizer(wxHORIZONTAL);
    m_box_sizer = new wxBoxSizer(wxVERTICAL);
    m_box_sizer->Add(m_sizer, 1, wxEXPAND);
    m_box_sizer->AddSpacer(FromDIP(3));

    // Add the vertical sizer to the main horizontal sizer
    main_sizer->Add(m_box_sizer, 1, wxEXPAND);

    // Create the auto mapping button
    //m_autoMappingButton = new wxButton(this, wxID_ANY, _L("Auto Mapping"));
    //m_autoMappingButton->SetBackgroundColour(wxColour(38,38,38)); // Set background color to grey
    //main_sizer->Add(m_autoMappingButton, 0, wxALIGN_RIGHT | wxALL, 5);

    // Set the main sizer for the panel
    this->SetSizer(main_sizer);

    // Bind the button click event to the on_auto_mapping method
    //m_autoMappingButton->Bind(wxEVT_BUTTON, &PrinterBoxFilamentPanel::on_auto_mapping, this);

    m_timer = new wxTimer();
    m_timer->SetOwner(this);
    Bind(wxEVT_TIMER, &PrinterBoxFilamentPanel::OnTimer, this);

    m_box_color_pop_panel = new BoxColorPopPanel(this);
    m_box_color_pop_panel->Hide();

}

void PrinterBoxFilamentPanel::on_auto_device_filament_mapping()
{
    if(m_device_data.materialBoxes.empty())
        return;
    if (m_device_data.deviceType == 1) {
        wxGetApp().mainframe->get_printer_mgr_view()->update_current_cxy_device_filament(m_device_data.mac);
        return;
    } else {
        wxPostEvent(Slic3r::GUI::wxGetApp().plater(), wxCommandEvent(Slic3r::GUI::EVT_AUTO_SYNC_CURRENT_DEVICE_FILAMENT));   
    }
}

void PrinterBoxFilamentPanel::on_show_box_color_selection(wxPoint popup_pos, int sync_filament_item_index)
{
    try {
        if (m_device_data.deviceType == 1) {
            nlohmann::json commandJson;
            nlohmann::json dataJson;
            dataJson["device_id"]  = m_device_data.mac;
            commandJson["command"] = "update_current_device";
            commandJson["data"]    = dataJson;
            auto jsonStr           = RemotePrint::Utils::url_encode(commandJson.dump(-1, ' ', true));
            wxGetApp().mainframe->get_printer_mgr_view()->ExecuteScriptCommand(jsonStr);
        }
        if(m_box_color_pop_panel)
        {
            int displayIndex = wxDisplay::GetFromPoint(popup_pos);
            if (displayIndex == wxNOT_FOUND) {
                displayIndex = 0;
            }

            wxDisplay display(displayIndex);
            wxRect screenRect = display.GetGeometry();

            wxSize panelSize = m_box_color_pop_panel->GetSize();

            if (popup_pos.x + panelSize.GetWidth() > screenRect.GetRight())
            {
                popup_pos.x = screenRect.GetRight() - panelSize.GetWidth();
            }

            m_box_color_pop_panel->SetPosition(popup_pos);
            m_box_color_pop_panel->set_filament_item_index(sync_filament_item_index);
            m_box_color_pop_panel->init_by_device_data(m_device_data);
            m_box_color_pop_panel->Popup();
            m_box_color_pop_panel->select_first_on_show();
        }
    } catch (std::exception& e) {
    
    }

}

void PrinterBoxFilamentPanel::on_auto_mapping(wxCommandEvent &event)
{
    on_auto_device_filament_mapping();
}

// on the left side, draw 4(or less) OneBoxFilamentColorItems, each row has two OneBoxFilamentColorItems at the most;
// on the right side, draw the "auto mapping" button
void PrinterBoxFilamentPanel::OnPaint(wxPaintEvent& event)
{
    wxPaintDC dc(this);

}

void PrinterBoxFilamentPanel::update_device_data(const DM::Device& device_data)
{
    try {
        m_device_data = device_data;
        update_box_filament_items();
    } catch (const std::exception& e) {
        return;
    }

}

void PrinterBoxFilamentPanel::update_box_filament_items()
{
    // 清空现有的 OneBoxFilamentColorItem 和 OneFilamentColorItem
    for (auto& item : m_filament_box_items) {
        item->Destroy();
    }
    m_filament_box_items.clear();

    if (m_device_data.materialBoxes.empty()) {
        return;
    }

    std::sort(m_device_data.materialBoxes.begin(), m_device_data.materialBoxes.end(),
            [](const DM::MaterialBox& a, const DM::MaterialBox& b) { return a.box_type > b.box_type; });

    bool has_exact_material = false;
    {
        wxWindowUpdateLocker freeze_guard(this);
        for (const auto& materialBox : m_device_data.materialBoxes) {
            // K3 and CFS Nano do not display the external rack entry.
            if (materialBox.box_type == 1 &&
                (m_device_data.model == "F030" ||
                 (m_device_data.valid && m_device_data.model == "F039") ||
                 m_device_data.cfsName == "MF049"))
                continue;

            OneBoxFilamentColorItem* one_box_item = new OneBoxFilamentColorItem(this, wxDefaultSize);
            assert(one_box_item);
            one_box_item->update_ui_item_info_by_material_box_info(materialBox,m_device_data.cfsName);

            m_filament_box_items.push_back(one_box_item);
            for (const auto& material : materialBox.materials) {
                if ((materialBox.box_type == 0 || materialBox.box_type == 2) && !material.color.empty()) {
                    has_exact_material = true;
                    break;
                }
            }

            m_sizer->Add(one_box_item, 0, wxTOP | wxBOTTOM, FromDIP(5));
            m_sizer->Layout();
            this->GetParent()->Layout();
        }
    }
    if (m_funcExactMaterialCb) {
        m_funcExactMaterialCb(has_exact_material);
    }

}

bool PrinterBoxFilamentPanel::Show(bool bShow)
{
    if (bShow) 
    {
        if (!m_timer->IsRunning()) 
        {
            m_timer->Start(6000);
        }
    }
    else {
        if (m_timer->IsRunning()) 
        {
            m_timer->Stop();
        }
    }

    return wxPanel::Show(bShow);

}

void PrinterBoxFilamentPanel::OnTimer(wxTimerEvent& event)
{
    m_sizer->Layout();
    this->GetParent()->Layout();
    try {

    nlohmann::json printer = DM::DataCenter::Ins().get_current_device();
    DM::Device device_data= DM::Device::deserialize(printer);

    if (device_data.valid) {
        if (printer.contains("boxsInfo") && printer["boxsInfo"].contains("materialBoxs")) {
            auto& materialBoxs = printer["boxsInfo"]["materialBoxs"];


            // 比较 device_data 的 materialBoxes 与 m_device_data 的 materialBoxes
            bool materialBoxesEqual = device_data.cfsName == m_device_data.cfsName;
            try {
                if (device_data.materialBoxes.size() == m_device_data.materialBoxes.size()) {
                    for (const auto& box : device_data.materialBoxes) {
                        if (!DM::MaterialBox::findAndCompareMaterialBoxes(m_device_data.materialBoxes, box)) {
                            materialBoxesEqual = false;
                            break;
                        }
                    }
                } else {
                    materialBoxesEqual = false;
                }
            } catch (std::exception& e) {
                materialBoxesEqual = true;
            }


            if (!materialBoxesEqual) {
                update_device_data(device_data);
                if (m_funcMaterialBoxesChangedCb) {
                    m_funcMaterialBoxesChangedCb();
                }
            }

        }
    }
    else {
        Slic3r::GUI::wxGetApp().sidebar().show_box_filament_content(false);
    }

    }
    catch (std::exception& e) {
    
    }

}

PrinterBoxFilamentPanel::~PrinterBoxFilamentPanel()
{
    if (m_timer->IsRunning()) {
        m_timer->Stop();
    }

    if(m_timer)
    {
        delete m_timer;
        m_timer = nullptr;
    }
}

} // namespace RemotePrint
