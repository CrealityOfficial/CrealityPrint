#include "TabCtrl.hpp"
#include "Label.hpp"
#include "../GUI.hpp"

#include <algorithm>
#include <wx/dc.h>
#include <wx/fontenum.h>

wxDEFINE_EVENT( wxEVT_TAB_SEL_CHANGING, wxCommandEvent );
wxDEFINE_EVENT( wxEVT_TAB_SEL_CHANGED, wxCommandEvent );

BEGIN_EVENT_TABLE(TabCtrl, StaticBox)

EVT_KEY_DOWN(TabCtrl::keyDown)

END_EVENT_TABLE()

/*
 * Called by the system of by wxWidgets when the panel needs
 * to be redrawn. You can also trigger this call by
 * calling Refresh()/Update().
 */

#define TAB_BUTTON_SPACE 2
#define TAB_BUTTON_PADDING_X 2
#define TAB_BUTTON_PADDING_Y 2
#define TAB_BUTTON_PADDING TAB_BUTTON_PADDING_X, TAB_BUTTON_PADDING_Y

namespace {

constexpr int tab_label_size = 14;
constexpr int tab_line_height = 22;
constexpr int tab_text_gap = 36;
constexpr int tab_padding = 4;
constexpr int tab_underline_gap = 3;
constexpr int tab_underline_height = 2;

wxFont preset_tab_font(const wxWindow& window)
{
    wxFont font = Label::Body_14;
    static const bool has_noto = wxFontEnumerator::IsValidFacename("Noto Sans SC");
    if (has_noto)
        font.SetFaceName("Noto Sans SC");
    font.SetWeight(wxFONTWEIGHT_NORMAL);
#if defined(__WXMSW__) || defined(__WXGTK__)
    font.SetFractionalPointSize(tab_label_size * 72.0 / 96.0);
#ifdef __WXMSW__
    font.WXAdjustToPPI(window.GetDPI());
#endif
#else
    font.SetPixelSize(wxSize(0, window.FromDIP(tab_label_size)));
#endif
    return font;
}

int preferred_tab_gap(const wxWindow& window)
{
    return window.FromDIP(tab_text_gap) - 2 * window.FromDIP(tab_padding);
}

class PresetTabSizer final : public wxBoxSizer
{
public:
    explicit PresetTabSizer(TabCtrl& tabs) : wxBoxSizer(wxHORIZONTAL), m_tabs(tabs) {}

    void RepositionChildren(const wxSize&) override
    {
        const auto size = GetSize();
        const int gap_count = std::max(0, static_cast<int>(GetItemCount()) - 1);
        const int preferred_gap = preferred_tab_gap(m_tabs);
        int remaining_preferred = m_tabs.GetPreferredTabWidth() - gap_count * preferred_gap;
        const int gap = gap_count > 0 ? std::clamp((size.x - remaining_preferred) / gap_count, 0, preferred_gap) : 0;
        int remaining_width = std::clamp(size.x - gap_count * gap, 0, remaining_preferred);

        const int label_height = std::min(size.y, m_tabs.FromDIP(tab_line_height));
        const int underline_space = m_tabs.FromDIP(tab_underline_gap) + m_tabs.FromDIP(tab_underline_height);
        const int spare_height = size.y - label_height;
        wxPoint position = GetPosition() + wxPoint(0, std::max(0, std::min(spare_height / 2, spare_height - underline_space)));
        for (auto* item : GetChildren()) {
            const int preferred = item->GetProportion();
            const int width = remaining_preferred > 0 ? remaining_width * preferred / remaining_preferred : 0;
            item->SetDimension(position, wxSize(width, label_height));
            position.x += width + gap;
            remaining_width -= width;
            remaining_preferred -= preferred;
        }
    }

private:
    TabCtrl& m_tabs;
};

} // namespace

TabCtrl::TabCtrl(wxWindow *      parent,
                   wxWindowID      id,
                   const wxPoint & pos,
                   const wxSize &  size,
                   long            style,
                   bool            horizontal_tabs)
    : StaticBox(parent, id, pos, size, style), m_horizontal_tabs(horizontal_tabs)
{
#if 0
    radius = 5;
#else
    radius = 1;
#endif
    border_width = 0;
    SetBorderColor(0xcecece);
    if (m_horizontal_tabs) {
        sizer = new PresetTabSizer(*this);
        SetCornerRadius(0);
        SetFont(preset_tab_font(*this));
    } else {
        sizer = new wxBoxSizer(wxVERTICAL);
        sizer->AddSpacer(10);
    }
    SetSizer(sizer);
    Bind(wxEVT_COMMAND_BUTTON_CLICKED, &TabCtrl::buttonClicked, this);
    //wxString reason;
    //IsTransparentBackgroundSupported(&reason);
}

TabCtrl::~TabCtrl()
{
    delete images;
}

int TabCtrl::GetSelection() const { return sel; }
int TabCtrl::SelectItemByTitle(const wxString &title)
{
    for (size_t i = 0; i < btns.size(); ++i) {
        if (btns[i]->GetLabel() == title) {
            SelectItem(i);
            return i;
        }
    }
    SelectItem(-1);
    return -1;
}
void TabCtrl::SelectItem(int item)
{
    if (item == sel || !sendTabCtrlEvent(true))
        return;
    if (sel >= 0 && sel < btns.size()) {
        wxCommandEvent e(wxEVT_CHECKBOX);
        auto b = btns[sel];
        e.SetEventObject(b);
        b->GetEventHandler()->ProcessEvent(e);
    }
    sel = item;
    if (sel >= 0 && sel < btns.size()) {
        wxCommandEvent e(wxEVT_CHECKBOX);
        auto b = btns[sel];
        e.SetEventObject(b);
        b->GetEventHandler()->ProcessEvent(e);
    }
    sendTabCtrlEvent();
    relayout();
    Refresh();
}

void TabCtrl::Unselect()
{
    SelectItem(-1);
}

void TabCtrl::updateHorizontalTabWidth(Button& button)
{
    const int padding = FromDIP(tab_padding);
    button.SetPaddingSize(wxSize(padding, 0));
    button.wxWindow::SetMinSize(wxSize(0, FromDIP(tab_line_height)));
    sizer->GetItem(&button)->SetProportion(std::max(1, button.GetTextExtent(button.GetLabel()).x + 2 * padding));
}

int TabCtrl::GetPreferredTabWidth() const
{
    int width = 0;
    for (const auto* tab : sizer->GetChildren())
        width += tab->GetProportion();
    if (m_horizontal_tabs && sizer->GetItemCount() > 1)
        width += (static_cast<int>(sizer->GetItemCount()) - 1) * preferred_tab_gap(*this);
    return width;
}

void TabCtrl::Rescale()
{
    if (m_horizontal_tabs) {
        SetFont(preset_tab_font(*this));
        return;
    }
    for (auto* button : btns)
        button->Rescale();
}

bool TabCtrl::SetFont(wxFont const& font)
{
    StaticBox::SetFont(font);
    bold = font.Bold();
    for (size_t i = 0; i < btns.size(); ++i) {
        btns[i]->SetFont(i == sel && !m_horizontal_tabs ? bold : font);
        if (m_horizontal_tabs)
            updateHorizontalTabWidth(*btns[i]);
    }
    return true;
}

int TabCtrl::AppendItem(const wxString &item,
                     int image, int selImage,
                     void * clientData)
{
    Button * btn = new Button();
    btn->Create(this, item, "", wxBORDER_NONE);
    btn->SetFont(GetFont());
    btn->SetTextColor(StateColor(
        std::make_pair(0xFFFFFF, (int) StateColor::NotChecked),
        std::make_pair(0xFFFFFF, (int) StateColor::Normal)));

    btn->SetBackgroundColor(StateColor(
        std::make_pair(*wxWHITE, (int)StateColor::NotChecked),
        std::make_pair(0x17CC5F, (int)StateColor::Normal),
        std::make_pair(0x17CC5F, (int)StateColor::NotHovered)));
    btn->SetCornerRadius(0);
    btn->SetPaddingSize({TAB_BUTTON_PADDING});
    btns.push_back(btn);
    if (m_horizontal_tabs) {
        btn->UseToolbarButtonFeedback();
        btn->SetToolTip(item);
        sizer->Add(btn, 1);
        SetItemTextColour(btns.size() - 1, nullptr);
        updateHorizontalTabWidth(*btn);
        return btns.size() - 1;
    }
    if (btns.size() > 1)
        sizer->GetItem(sizer->GetItemCount() - 1)->SetMinSize({0, 0});
    //sizer->Add(btn, wxSizerFlags().Center().Border(wxALL, 0));
    sizer->Add(btn, 1, wxEXPAND | wxALL, 5);
    //sizer->AddStretchSpacer(1);
    relayout();
    return btns.size() - 1;
}

bool TabCtrl::DeleteItem(int item)
{
    return false;
}

void TabCtrl::DeleteAllItems()
{
    sizer->Clear(true);
    if (!m_horizontal_tabs)
        sizer->AddSpacer(10);
    btns.clear();
    if (sel >= 0) {
        sel = -1;
        sendTabCtrlEvent();
    }
}

unsigned int TabCtrl::GetCount() const { return btns.size(); }

wxString TabCtrl::GetItemText(unsigned int item) const
{
    return item < btns.size() ? btns[item]->GetLabel() : wxString{};
}

void TabCtrl::SetItemText(unsigned int item, wxString const &value)
{
    if (item >= btns.size()) return;
    btns[item]->SetLabel(value);
    if (m_horizontal_tabs) {
        btns[item]->SetToolTip(value);
        updateHorizontalTabWidth(*btns[item]);
    }
}

bool TabCtrl::GetItemBold(unsigned int item) const
{
    if (item >= btns.size()) return false;
    return btns[item]->GetFont() == bold;
}

void TabCtrl::SetItemBold(unsigned int item, bool bold)
{
    if (item >= btns.size()) return;
    btns[item]->SetFont(bold && !m_horizontal_tabs ? this->bold : GetFont());
    btns[item]->Rescale();
    if (m_horizontal_tabs)
        btns[item]->wxWindow::SetMinSize(wxSize(0, FromDIP(tab_line_height)));
}

void* TabCtrl::GetItemData(unsigned int item) const
{
    if (item >= btns.size()) return nullptr;
    return btns[item]->GetClientData();
}

void TabCtrl::SetItemData(unsigned int item, void* clientData)
{
    if (item >= btns.size()) return;
    btns[item]->SetClientData(clientData);
}

void TabCtrl::AssignImageList(wxImageList* imageList)
{
    if (images == imageList) return;
    delete images;
    images = imageList;
}

void TabCtrl::SetItemTextColour(unsigned int item, const wxColour* modified_colour)
{
    if (item >= btns.size())
        return;

    if (modified_colour) {
        btns[item]->SetTextColor(*modified_colour);
    } else {
        const wxColour inactive(m_horizontal_tabs ? "#686D79" : "#CBCBCC");
        const wxColour active(m_horizontal_tabs ? "#20232D" : "#000000");
        btns[item]->SetTextColor(StateColor(
            std::make_pair(inactive, static_cast<int>(StateColor::NotChecked)),
            std::make_pair(active, static_cast<int>(StateColor::Normal))));
    }
}

int TabCtrl::GetFirstVisibleItem() const
{
    return btns.size() == 0 ? -1 : 0;
}

int TabCtrl::GetNextVisible(int item) const
{
    return ++item < btns.size() ? item : -1;
}

bool TabCtrl::IsVisible(unsigned int item) const
{
    return true;
}

void TabCtrl::AppendSpacer()
{
    sizer->AddStretchSpacer();
}

void TabCtrl::DoSetSize(int x, int y, int width, int height, int sizeFlags)
{
    wxWindow::DoSetSize(x, y, width, height, sizeFlags);
    if (sizeFlags & wxSIZE_USE_EXISTING) return;
    relayout();
}

#ifdef __WIN32__

WXLRESULT TabCtrl::MSWWindowProc(WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam)
{
    if (nMsg == WM_GETDLGCODE) { return DLGC_WANTARROWS; }
    return wxWindow::MSWWindowProc(nMsg, wParam, lParam);
}

#endif

void TabCtrl::relayout()
{
    //int offset = 10;
    //int item = sel + 1;
    //int first = 0;
    //for (int i = 0; i < item; ++i)
    //    offset += btns[i]->GetMinSize().x + TAB_BUTTON_SPACE * 2;
    //if (item < btns.size())
    //    offset += btns[item]->GetMinSize().x + TAB_BUTTON_SPACE * 2;
    //int  width = GetSize().x;
    //auto sizer = GetSizer();
    //for (int i = 0; i < btns.size(); ++i) {
    //    auto size = btns[i]->GetMinSize().x + TAB_BUTTON_SPACE * 2;
    //    if (i < sel && offset > width) {
    //        sizer->Show(i * 2 + 1, false);
    //        sizer->Show(i * 2 + 2, false);
    //        offset -= size;
    //        first = i + 1;
    //    } else if (i <= item) {
    //        sizer->Show(i * 2 + 1, true);
    //        sizer->Show(i * 2 + 2, true);
    //    } else if (offset <= width) {
    //        sizer->Show(i * 2 + 1, true);
    //        sizer->Show(i * 2 + 2, true);
    //        offset += size;
    //        item = i;
    //    } else {
    //        sizer->Show(i * 2 + 1, false);
    //        sizer->Show(i * 2 + 2, false);
    //    }
    //    sizer->GetItem(i * 2 + 2)->SetMinSize({0, 0});
    //}
    //if (item >= btns.size())
    //    -- item;
    //// Keep spacing 2 ~ 10 TAB_BUTTON_SPACE
    //int b = GetSize().x - offset - 10 - (item + 1 - first) * TAB_BUTTON_SPACE * 8;
    //sizer->GetItem(item * 2 + 2)->SetMinSize({b > 0 ? b : 0, 0});
    //sizer->Layout();
}

void TabCtrl::buttonClicked(wxCommandEvent &event)
{
    SetFocus();
    auto btn  = event.GetEventObject();
    auto iter = std::find(btns.begin(), btns.end(), btn);
    SelectItem(iter == btns.end() ? -1 : iter - btns.begin());
}

void TabCtrl::keyDown(wxKeyEvent &event)
{
    switch (event.GetKeyCode()) {
    case WXK_UP:
    case WXK_DOWN:
    case WXK_LEFT:
    case WXK_RIGHT:
        if ((event.GetKeyCode() == WXK_UP || event.GetKeyCode() == WXK_LEFT) && GetSelection() > 0) {
            SelectItem(GetSelection() - 1);
        } else if ((event.GetKeyCode() == WXK_DOWN || event.GetKeyCode() == WXK_RIGHT) && GetSelection() + 1 < btns.size()) {
            SelectItem(GetSelection() + 1);
        }
        break;
    }
}

void TabCtrl::doRender(wxDC& dc)
{
    wxSize size = GetSize();
    int states = state_handler.states();
    if (m_horizontal_tabs) {
        Slic3r::GUI::paint_settings_panel_background(dc, *this);
        if (sel >= 0 && sel < int(btns.size())) {
            const wxRect rect = btns[sel]->GetRect();
            const int width = std::min(rect.width, GetTextExtent(btns[sel]->GetLabel()).x);
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(wxColour("#1FCA63")));
            dc.DrawRectangle(rect.x + (rect.width - width) / 2, rect.y + rect.height + FromDIP(tab_underline_gap),
                width, FromDIP(tab_underline_height));
        }
        return;
    }
    if (sel < 0) { return; }

    auto x1 = btns[sel]->GetPosition().x;
    auto x2 = x1 + btns[sel]->GetSize().x;
    const int BS2 = (1 + border_width) / 2;
#if 0
    const int BS = border_width / 2;
    x1 -= TAB_BUTTON_SPACE; x2 += TAB_BUTTON_SPACE;
    dc.SetPen(wxPen(border_color.colorForStates(states), border_width));
    dc.SetBrush(*wxTRANSPARENT_BRUSH);
    dc.DrawLine(0, size.y - BS2, x1 - radius + BS2, size.y - BS2);
    dc.DrawArc(x1 - radius, size.y, x1, size.y - radius, x1 - radius, size.y - radius);
    dc.DrawLine(x1, size.y - radius, x1, radius);
    dc.DrawArc(x1 + radius, 0, x1, radius, x1 + radius, radius);
    dc.DrawLine(x1 + radius, BS, x2 - radius, BS);
    dc.DrawArc(x2, radius, x2 - radius, 0, x2 - radius, radius);
    dc.DrawLine(x2, radius, x2, size.y - radius);
    dc.DrawArc(x2, size.y - radius, x2 + radius, size.y, x2 + radius, size.y - radius);
    dc.DrawLine(x2 + radius - BS2, size.y - BS2, size.x, size.y - BS2);
#else
    dc.SetPen(wxPen(border_color.colorForStates(states), border_width));
    dc.DrawLine(0, size.y - BS2, size.x, size.y - BS2);
    wxColour c(0xf2, 0x75, 0x4e, 0xff);
    dc.SetPen(wxPen(c, 1));
    dc.SetBrush(c);
    dc.DrawRoundedRectangle(x1 - radius, size.y - BS2 - border_width * 3, x2 + radius * 2 - x1, border_width * 3, radius);
#endif
}

bool TabCtrl::sendTabCtrlEvent(bool changing)
{
    wxCommandEvent event(changing ? wxEVT_TAB_SEL_CHANGING : wxEVT_TAB_SEL_CHANGED, GetId());
    event.SetEventObject(this);
    event.SetInt(sel);
    GetEventHandler()->ProcessEvent(event);
    return true;
}
