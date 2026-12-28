#include "TextDisplay.hpp"
#include "Label.hpp"
#include <algorithm>
#include <wx/gdicmn.h>

BEGIN_EVENT_TABLE(TextDisplay, wxPanel)
    EVT_PAINT(TextDisplay::paintEvent)
    EVT_MOTION(TextDisplay::OnMouseMove)
END_EVENT_TABLE()

TextDisplay::TextDisplay()
    : m_text_left(true)
{
}

TextDisplay::TextDisplay(wxWindow* parent, const wxString& text, const wxString& icon, const wxPoint& pos, const wxSize& size, long style)
    : m_text_left(true)
{
    Create(parent, text, icon, pos, size, style);
}

void TextDisplay::Create(wxWindow* parent, const wxString& text, const wxString& icon, const wxPoint& pos, const wxSize& size, long style)
{
    StaticBox::Create(parent, wxID_ANY, pos, size, style);
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    StaticBox::SetFont(Label::Body_13);
    trackInputStates();
    SetLabelColor(StateColor(
        std::make_pair(wxColour("#ACACAC"), (int) StateColor::Disabled), // ORCA: Use same color for disabled text on combo boxes
        std::make_pair(0x000000, (int) StateColor::Normal)));

    state_handler.update_binds();
    if (!icon.IsEmpty()) {
        this->m_icon = ScalableBitmap(this, icon.ToStdString(), 16);
    }
    SetLabel(text);
}

void TextDisplay::SetLabel(const wxString& label)
{
    wxWindow::SetLabel(label);
    SetToolTip(label);
    messureSize();
    Refresh();
}

void TextDisplay::SetTextLeft(bool text_left)
{
    m_text_left = text_left;
    Refresh();
}

void TextDisplay::SetIcon(const wxString& icon)
{
    if (this->m_icon.name() == icon.ToStdString())
        return;
    this->m_icon = ScalableBitmap(this, icon.ToStdString(), 16);
    messureSize();
    Refresh(false);
}

void TextDisplay::SetLabelColor(StateColor const &color)
{
    label_color = color;
    state_handler.update_binds();
}

void TextDisplay::messureSize()
{
    wxSize size = GetSize();
    wxClientDC dc(this);
    dc.SetFont(GetFont());
    labelSize = dc.GetTextExtent(wxWindow::GetLabel());
    // Derive a sensible control height from the actual text height (and the icon, if
    // any) plus DPI-aware vertical padding. Using the measured text height keeps the
    // box from collapsing on high-DPI screens, where a hard-coded pixel height would
    // leave it squashed. The previous code used a zeroed textSize, which produced a
    // fixed 8px height regardless of DPI.
    int content_h = std::max(labelSize.y, m_icon.bmp().IsOk() ? m_icon.GetBmpSize().y : 0);
    int h = content_h + FromDIP(8);
    if (size.y < h) {
        size.y = h;
    }
    wxSize minSize = size;
    minSize.x = GetMinWidth();
    SetMinSize(minSize);
    SetSize(size);
}

void TextDisplay::OnMouseMove(wxMouseEvent& event)
{
    wxPoint pos = event.GetPosition();
    if (m_iconRect.Contains(pos)) {
        SetCursor(wxCURSOR_HAND);
    } else {
        SetCursor(wxCURSOR_ARROW);
    }
    event.Skip();
}

void TextDisplay::paintEvent(wxPaintEvent& evt)
{
    wxAutoBufferedPaintDC dc(this);
    render(dc);
}

void TextDisplay::render(wxDC& dc)
{
    const wxColour ink = inputTextColour(label_color.colorForStates(state_handler.states()));
    renderInput(dc, nullptr, ink);

    const int pad = FromDIP(5);
    wxRect text = GetClientRect();
    text.Deflate(pad, 0);
    m_iconRect = wxRect();
    if (m_icon.bmp().IsOk()) {
        const auto icon = m_icon.GetBmpSize();
        const int x = m_text_left ? text.GetRight() + 1 - icon.x : text.x;
        m_iconRect = wxRect(wxPoint(x, (text.height - icon.y) / 2), icon);
        dc.DrawBitmap(m_icon.bmp(), m_iconRect.GetPosition(), true);
        text.width -= icon.x + pad;
        if (!m_text_left)
            text.x += icon.x + pad;
    }
    if (text.width <= 0)
        return;

    // Reserve the folder icon before measuring. A path needs both the
    // drive prefix and the final directory, and '&' is a literal character.
    dc.SetFont(GetFont());
    dc.SetTextForeground(ink);
    const wxString path = wxControl::Ellipsize(GetLabel(), dc, wxELLIPSIZE_MIDDLE, text.width, wxELLIPSIZE_FLAGS_NONE);
    dc.DrawText(path, text.x, (text.height - dc.GetCharHeight()) / 2);
}
