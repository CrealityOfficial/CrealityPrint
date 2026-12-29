#include "AssemblyExportProgressWindow.hpp"

#include "../GUI_App.hpp"
#include "../I18N.hpp"
#include "../Widgets/Button.hpp"
#include "../Widgets/Label.hpp"
#include "../Widgets/ProgressBar.hpp"

#include <wx/dcclient.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/window.h>

#include <algorithm>

namespace Slic3r {
namespace GUI {

AssemblyExportProgressWindow::AssemblyExportProgressWindow(wxWindow *parent)
    : StyledDialog(parent, wxID_ANY, _L("Export"), wxDefaultPosition, wxDefaultSize, wxCAPTION)
{
    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* content = new wxBoxSizer(wxVERTICAL);
    content->SetMinSize(FromDIP(wxSize(360, -1)));
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    m_message = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
    m_message->SetForegroundColour(DialogStyle::Text());
    m_message->SetFont(::Label::Body_14);
    m_percent = new wxStaticText(this, wxID_ANY, "0%", wxDefaultPosition, wxDefaultSize, wxALIGN_RIGHT | wxST_NO_AUTORESIZE);
    m_percent->SetFont(::Label::Body_14);
    m_percent->SetForegroundColour(DialogStyle::Text());
    m_percent->SetMinSize(m_percent->GetTextExtent("100%") + FromDIP(wxSize(4, 2)));
    row->Add(m_message, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    row->Add(m_percent, 0, wxALIGN_CENTER_VERTICAL);
    content->Add(row, 0, wxEXPAND | wxBOTTOM, FromDIP(14));

    m_gauge = new ProgressBar(this);
    m_gauge->SetHeight(FromDIP(8));
    m_gauge->SetBackgroundColour(DialogStyle::Surface());
    m_gauge->SetProgressForedColour(DialogStyle::Divider());
    m_gauge->SetProgressBackgroundColour(wxColour("#1FCA63"));
    content->Add(m_gauge, 0, wxEXPAND);
    layout->Add(content, 1, wxEXPAND | wxALL, FromDIP(20));

    auto* footer = new wxPanel(this);
    DialogStyle::StyleFooter(*footer);
    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    actions->AddStretchSpacer();
    m_cancel = new Button(footer, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
    DialogStyle::StyleAction(*m_cancel);
    m_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_cancel(); });
    actions->Add(m_cancel, 0, wxALIGN_CENTER_VERTICAL);
    DialogStyle::SetFooterActions(*footer, actions, 12);
    layout->Add(footer, 0, wxEXPAND);
    SetDialogContentSizer(layout, true, HeaderSize::Compact);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        if (!event.CanVeto()) {
            event.Skip();
            return;
        }
        event.Veto();
        if (m_cancel->IsEnabled())
            on_cancel();
    });
    Fit();
}

void AssemblyExportProgressWindow::set_cancel_callback(std::function<void()> cb)
{
    m_cancel_cb = std::move(cb);
}

void AssemblyExportProgressWindow::enable_cancel(bool enable)
{
    if (m_cancel)
        m_cancel->Enable(enable);
}

void AssemblyExportProgressWindow::on_cancel()
{
    if (m_cancel)
        m_cancel->Enable(false);
    if (m_cancel_cb)
        m_cancel_cb();
}

void AssemblyExportProgressWindow::update_progress(const wxString &message, int value, int maximum, wxWindow *anchor)
{
    if (maximum <= 0)
        maximum = 1;
    value = std::max(0, std::min(value, maximum));

    const int percent = int(100LL * value / maximum);
    m_gauge->SetValue(percent);
    m_percent->SetLabelText(wxString::Format("%d%%", percent));

    wxClientDC dc(m_message);
    dc.SetFont(m_message->GetFont());
    wxString text;
    const int width = FromDIP(348) - m_percent->GetMinWidth();
    const wxSize extent = ::Label::split_lines(dc, width, message, text);
    if (m_message->GetLabelText() != text) {
        m_message->SetLabelText(text);
        m_message->SetMinSize(wxSize(width, extent.y + FromDIP(2)));
        Fit();
        Layout();
    }
    position_near_anchor(anchor);
    if (!IsShown())
        Show();
    Raise();
}

void AssemblyExportProgressWindow::position_near_anchor(wxWindow *anchor)
{
    if (!anchor)
        return;

    const wxSize anchor_size = anchor->GetClientSize();
    const wxSize win_size    = GetSize();
    const int margin         = FromDIP(16);
    wxPoint pos = anchor->ClientToScreen(wxPoint(margin, std::max(margin, anchor_size.y - win_size.y - margin)));
    Move(pos);
}

} // namespace GUI
} // namespace Slic3r
