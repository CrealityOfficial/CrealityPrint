#include "TextInputCtrl.hpp"
#include "DialogScroll.hpp"
#include "../GUI.hpp"
#include "Label.hpp"
#include "TextCtrl.h"
#include "slic3r/GUI/Widgets/Label.hpp"

#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/dcbuffer.h>
#include <algorithm>
#include <cmath>
#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#elif defined(__WXOSX__)
#include "../../Utils/MacDarkMode.hpp"
#endif
#include <boost/log/trivial.hpp>

#ifdef __WXMSW__
namespace {
class PresetTextEditor final : public TextCtrl
{
public:
    PresetTextEditor(wxWindow* parent, const wxString& text, long style)
    {
        // Create after construction so wxWidgets uses the overridden native style.
        Create(parent, wxID_ANY, text, wxDefaultPosition, wxDefaultSize, style);
        // Centre the text in compact single-row fields without reducing the
        // clickable area. Restore the whole editing rectangle as they grow.
        Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
            event.Skip();
            const int height = GetClientSize().y;
            const int line = GetCharHeight();
            if (height < line || !Slic3r::GUI::preset_parameter_surface(this))
                return;
            RECT rect{};
            ::SendMessageW(GetHandle(), EM_GETRECT, 0, reinterpret_cast<LPARAM>(&rect));
            const int top = height < 2 * line ? (height - line) / 2 : 0;
            if (rect.top != top) {
                rect.top = top;
                rect.bottom = height - top;
                ::SendMessageW(GetHandle(), EM_SETRECTNP, 0, reinterpret_cast<LPARAM>(&rect));
            }
        });
    }

protected:
    WXDWORD MSWGetStyle(long style, WXDWORD* exstyle) const override
    {
        // Keep native caret tracking and editing with the visible scrollbar supplied separately.
        return TextCtrl::MSWGetStyle(style, exstyle) | ES_AUTOVSCROLL;
    }
};

}
#endif

BEGIN_EVENT_TABLE(TextInputCtrl, wxPanel)

EVT_PAINT(TextInputCtrl::paintEvent)
EVT_SIZE(TextInputCtrl::OnSize)
END_EVENT_TABLE()

TextInputCtrl::TextInputCtrl(wxWindow* parent, int id, wxString text, const wxPoint& pos /*= wxDefaultPosition*/, const wxSize& size /*= wxDefaultSize*/, long style /*= 0*/)
{
    radius = 4;
    border_width = 1;
    border_color = StateColor(std::make_pair(0xDBDBDB, (int)StateColor::Disabled), std::make_pair(0x15BF59, (int)StateColor::Hovered),
        std::make_pair(0xDBDBDB, (int)StateColor::Normal));
    background_color = StateColor(std::make_pair(0xF0F0F1, (int)StateColor::Disabled), std::make_pair(*wxWHITE, (int)StateColor::Normal));
    text_color = (std::make_pair(0x909090, (int)StateColor::Disabled),
        std::make_pair(0x262E30, (int)StateColor::Normal));

    StaticBox::Create(parent, wxID_ANY, pos, size, style & ~wxTE_NO_VSCROLL);

#ifdef __WXMSW__
    if ((style & wxTE_MULTILINE) && (style & wxTE_NO_VSCROLL)) {
        text_ctrl = new PresetTextEditor(this, text, style | wxBORDER_NONE);
        m_scrollbar = Slic3r::GUI::DialogStyle::PresetScrollBar(*text_ctrl);
    } else
#endif
        text_ctrl = new TextCtrl(this, wxID_ANY, text, wxDefaultPosition, wxDefaultSize, style | wxBORDER_NONE);
#ifdef __WXOSX__
    if (text_ctrl->IsMultiLine())
        Slic3r::GUI::use_overlay_text_scrollers(text_ctrl->GetHandle());
#endif
    text_ctrl->SetBackgroundColour(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(state_handler.states())));
    text_ctrl->SetForegroundColour(text_color.colorForStates(state_handler.states()));

    state_handler.attach_child(text_ctrl);
    trackInputStates();

    auto* sizer = new wxBoxSizer(m_scrollbar ? wxHORIZONTAL : wxVERTICAL);
    SetSizer(sizer);
    sizer->Add(text_ctrl, 1, wxEXPAND | (m_scrollbar ? (wxTOP | wxLEFT | wxBOTTOM) : wxALL), 4);
    if (m_scrollbar)
        sizer->Add(m_scrollbar, 0, wxEXPAND | wxTOP | wxBOTTOM | wxRIGHT, 4);


    text_ctrl->Bind(wxEVT_KILL_FOCUS, [this](auto& e) {
        if (this->IsBeingDeleted()) {
            wxString value_del = text_ctrl ? text_ctrl->GetValue() : wxString();
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " TextInputCtrl(KILL_FOCUS): window being deleted, skip (id=" << GetId() << ") value='" << value_del.ToStdString() << "'";
            e.Skip();
            return;
        }
        // 同步本地分发保持原有流程
        e.SetId(GetId());
        ProcessEventLocally(e);
        e.Skip();
        });
    text_ctrl->Bind(wxEVT_TEXT_ENTER, [this](auto& e) {
        e.SetId(GetId());
        ProcessEventLocally(e);
        });

    
}
bool TextInputCtrl::Enable(bool enable)
{
    bool result = text_ctrl->Enable(enable) && wxWindow::Enable(enable);
    if (result) {
        wxCommandEvent e(EVT_ENABLE_CHANGED);
        e.SetEventObject(this);
        GetEventHandler()->ProcessEvent(e);
        text_ctrl->SetBackgroundColour(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(state_handler.states())));
        text_ctrl->SetForegroundColour(text_color.colorForStates(state_handler.states()));
    }
    return result;
}

void TextInputCtrl::paintEvent(wxPaintEvent& evt)
{
    wxPaintDC dc(this);
    renderInput(dc, text_ctrl, text_color.colorForStates(state_handler.states()));
}

int TextInputCtrl::GetContentHeight() const
{
    const int line = text_ctrl->GetCharHeight();
    // Count visual lines at the current editor width, including soft wraps.
#ifdef __WXOSX__
    const int height = Slic3r::GUI::text_view_content_height(text_ctrl->GetHandle());
#elif defined(__WXGTK__)
    const int height = text_ctrl->PositionToCoords(text_ctrl->GetLastPosition()).y -
                       text_ctrl->PositionToCoords(0).y + line;
#else
    const int height = text_ctrl->GetNumberOfLines() * line;
#endif
    const int padding = 2 * GetSizer()->GetItem(text_ctrl)->GetBorder();
    if (Slic3r::GUI::preset_parameter_surface(this)) {
        // Use the wrapped line count. Keep a usable empty editor and let
        // longer scripts scroll internally rather than grow the whole page.
        return std::max(FromDIP(34), std::min(height, 8 * line) + padding);
    }
    return std::max(line, height) + padding + FromDIP(4);
}

bool TextInputCtrl::ShouldScrollText(const wxWindow& source) const
{
#ifdef __WXMSW__
    return m_scrollbar && (&source == m_scrollbar || (&source == text_ctrl && text_ctrl->HasFocus())) &&
        Slic3r::GUI::DialogStyle::TextOverflows(*text_ctrl);
#elif defined(__WXOSX__)
    // wxTextCtrl::GetScrollRange() does not reflect the native NSScrollView.
    return &source == text_ctrl && text_ctrl->HasFocus() &&
        Slic3r::GUI::text_view_has_vertical_overflow(text_ctrl->GetHandle());
#else
    (void)source;
    return false;
#endif
}

void TextInputCtrl::Rescale()
{
    if (text_ctrl == nullptr)
        return;

    text_ctrl->SetFont(Label::Body_14);
    if (m_scrollbar) {
        m_scrollbar->SetMinSize(wxSize(FromDIP(10), -1));
        m_scrollbar->Refresh(false);
    }
    text_ctrl->InvalidateBestSize();
    InvalidateBestSize();
    Layout();
    Refresh();
}

void TextInputCtrl::OnSize(wxSizeEvent& event)
{
    event.Skip();
    Layout();
    Refresh();
}
