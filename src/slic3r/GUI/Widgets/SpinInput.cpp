#include "SpinInput.hpp"
#include "ControlAppearance.hpp"
#include "InputMetrics.hpp"
#include "../GUI_App.hpp"
#include "../SidebarLayout.hpp"
#include "Label.hpp"
#include "Button.hpp"
#include "TextCtrl.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <wx/graphics.h>
#include <wx/utils.h>

namespace {

class SpinArrowButton final : public Button
{
public:
    SpinArrowButton(wxWindow* parent, const wxTextCtrl& editor, bool increment)
        : Button(parent, wxEmptyString, wxEmptyString, wxBORDER_NONE), m_editor(editor), m_increment(increment)
    {
        SetCornerRadius(0);
        SetPaddingSize(wxSize(0, 0));
        DisableFocusFromKeyboard();
        trackInputStates();
        Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent& event) {
            state_handler.set_state(0, StateColor::Pressed);
            Refresh(false);
            event.Skip();
        });
    }

protected:
    void doRender(wxDC& dc) override
    {
        const bool dark = Slic3r::GUI::wxGetApp().dark_mode();
        const bool enabled = Slic3r::GUI::enabled_for_paint(*this);
        const bool hovered = enabled && (GetState() & StateColor::Hovered);
        const bool pressed = enabled && HasCapture() && wxGetMouseState().LeftIsDown();

        const wxColour arrow = enabled ? wxColour(dark ? "#B8C1CD" : "#526173")
                                       : wxColour(dark ? "#7C8794" : "#9199A6");
        dc.SetBackground(wxBrush(m_editor.GetBackgroundColour()));
        dc.Clear();

        const wxSize size = GetClientSize();
        const double u = FromDIP(100) / 100.0;
        if (size.x <= 2.0 * u || size.y <= 2.0 * u)
            return;

        const double cx = size.x * 0.5;
        const double cy = size.y * 0.5;
        const double half_width = 3.5 * u;
        const double rise = 1.5 * u * (m_increment ? 1 : -1);
        if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::CreateFromUnknownDC(dc)}) {
            gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
            gc->SetPen(*wxTRANSPARENT_PEN);

            // Each button paints its half of the same soft, rounded background.
            const wxRect editor_rect = m_editor.GetRect();
            const double top = editor_rect.y - GetPosition().y;
            gc->SetBrush(wxBrush(dark ? wxColour(255, 255, 255, 9) : wxColour(82, 97, 115, 8)));
            gc->DrawRoundedRectangle(0, top, size.x, editor_rect.height, 4.0 * u);

            if (hovered || pressed) {
                const wxColour feedback = pressed ? wxColour(31, 202, 99, dark ? 46 : 35)
                    : (dark ? wxColour(255, 255, 255, 22) : wxColour(82, 97, 115, 17));
                gc->SetBrush(wxBrush(feedback));
                const double inset = 0.75 * u;
                gc->DrawRoundedRectangle(inset, inset, size.x - 2.0 * inset, size.y - 2.0 * inset, 2.5 * u);
            }

            wxGraphicsPenInfo pen(arrow, 1.25 * u);
            pen.Cap(wxCAP_ROUND).Join(wxJOIN_ROUND);
            gc->SetPen(gc->CreatePen(pen));
            const wxPoint2DDouble points[] = {
                {cx - half_width, cy + rise}, {cx, cy - rise}, {cx + half_width, cy + rise}
            };
            gc->StrokeLines(3, points);
        } else {
            const wxPoint points[] = {
                {int(std::lround(cx - half_width)), int(std::lround(cy + rise))},
                {int(std::lround(cx)), int(std::lround(cy - rise))},
                {int(std::lround(cx + half_width)), int(std::lround(cy + rise))}
            };
            dc.SetPen(wxPen(arrow, std::max(1, FromDIP(1))));
            dc.DrawLines(3, points);
        }
    }

private:
    const wxTextCtrl& m_editor;
    const bool m_increment;
};

} // namespace

wxDEFINE_EVENT(EVT_SPINCTRL_TEXT, wxCommandEvent);

BEGIN_EVENT_TABLE(SpinInput, wxPanel)

EVT_KEY_DOWN(SpinInput::keyPressed)
//EVT_MOUSEWHEEL(SpinInput::mouseWheelMoved)

EVT_PAINT(SpinInput::paintEvent)

END_EVENT_TABLE()

/*
 * Called by the system of by wxWidgets when the panel needs
 * to be redrawn. You can also trigger this call by
 * calling Refresh()/Update().
 */

SpinInput::SpinInput()
    : label_color(std::make_pair(0x909090, (int) StateColor::Disabled), std::make_pair(0x6B6B6B, (int) StateColor::Normal))
    , text_color(std::make_pair(0x909090, (int) StateColor::Disabled), std::make_pair(0x262E30, (int) StateColor::Normal))
    , text_updating(false)
{
    radius = 4;
    border_width     = 1;
    border_color     = StateColor(std::make_pair(0xDBDBDB, (int) StateColor::Disabled), std::make_pair(wxColour("#15BF59"), (int) StateColor::Hovered),
                              std::make_pair(0xDBDBDB, (int) StateColor::Normal));
    background_color = StateColor(std::make_pair(0xF0F0F1, (int) StateColor::Disabled), std::make_pair(*wxWHITE, (int) StateColor::Normal));
}


SpinInput::SpinInput(wxWindow *parent,
                     wxString       text,
                     wxString       label,
                     const wxPoint &pos,
                     const wxSize & size,
                     long           style,
                     int min, int max, int initial)
    : SpinInput()
{
    Create(parent, text, label, pos, size, style, min, max, initial);
}

void SpinInput::Create(wxWindow *parent, 
                     wxString       text,
                     wxString       label,
                     const wxPoint &pos,
                     const wxSize & size,
                     long           style,
                     int min, int max, int initial)
{
    StaticBox::Create(parent, wxID_ANY, pos, size);
    SetFont(Label::Body_12);
    wxWindow::SetLabel(label);
    state_handler.attach({&label_color, &text_color});
    state_handler.update_binds();
    text_ctrl = new TextCtrl(this, wxID_ANY, text, {20, 4}, wxDefaultSize, style | wxBORDER_NONE | wxTE_PROCESS_ENTER, wxTextValidator(wxFILTER_DIGITS));
#ifdef __WXMSW__
    // A single-line EDIT paints its own background. Keep its value visible
    // between the owner's WM_ERASEBKGND and the deferred WM_PAINT.
    if (Slic3r::GUI::in_process_parameter_list(this))
        text_ctrl->SetBackgroundStyle(wxBG_STYLE_PAINT);
#endif
    text_ctrl->SetFont(Label::Body_13);
    text_ctrl->SetBackgroundColour(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(state_handler.states())));
    text_ctrl->SetForegroundColour(text_color.colorForStates(state_handler.states()));
    text_ctrl->SetInitialSize(text_ctrl->GetBestSize());
    state_handler.attach_child(text_ctrl);
    trackInputStates();
    text_ctrl->Bind(wxEVT_TEXT, &SpinInput::onTextChanged, this);
    text_ctrl->Bind(wxEVT_KILL_FOCUS, &SpinInput::onTextLostFocus, this);
    text_ctrl->Bind(wxEVT_TEXT_ENTER, &SpinInput::onTextEnter, this);
    text_ctrl->Bind(wxEVT_KEY_DOWN, &SpinInput::keyPressed, this);
    text_ctrl->Bind(wxEVT_RIGHT_DOWN, [this](auto &e) {}); // disable context menu
    text_ctrl->Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent& e) {
        e.Skip();
        CallAfter([this]() {
            if (text_ctrl->HasFocus())
                text_ctrl->SelectAll();
        });
    });
    button_inc = createButton(true);
    button_dec = createButton(false);
    delta      = 0;
    timer.Bind(wxEVT_TIMER, &SpinInput::onTimer, this);

    long initialFromText;
    if (text.ToLong(&initialFromText)) initial = initialFromText;
    SetRange(min, max);
    SetValue(initial);
    messureSize();
}

void SpinInput::SetCornerRadius(double radius)
{
    this->radius = radius;
    Refresh();
}

void SpinInput::SetLabel(const wxString &label)
{
    wxWindow::SetLabel(label);
    messureSize();
    Refresh();
}

void SpinInput::SetLabelColor(StateColor const &color)
{
    label_color = color;
    state_handler.update_binds();
}

void SpinInput::SetTextColor(StateColor const &color)
{
    text_color = color;
    state_handler.update_binds();
}

void SpinInput::SetSize(wxSize const &size)
{
    StaticBox::SetSize(size);
    Rescale();
}

void SpinInput::SetValue(const wxString &text)
{
    long value;
    if ( text.ToLong(&value) )
        SetValue(value);
}

void SpinInput::SetValue(int value)
{
    if (value < min) value = min;
    else if (value > max) value = max;
    this->val = value;
    text_updating = true;
    text_ctrl->SetValue(wxString::FromDouble(value));
    text_updating = false;
}

int SpinInput::GetValue()const
{
    return val;
}

void SpinInput::SetRange(int min, int max)
{
    this->min = min;
    this->max = max;
    updateTextValidator();
}

void SpinInput::updateTextValidator()
{
    if (!text_ctrl)
        return;

    wxTextValidator validator(min < 0 ? wxFILTER_INCLUDE_CHAR_LIST : wxFILTER_DIGITS);
    if (min < 0)
        validator.SetCharIncludes("-0123456789");
    text_ctrl->SetValidator(validator);
}

void SpinInput::DoSetToolTipText(wxString const &tip)
{ 
    wxWindow::DoSetToolTipText(tip);
    text_ctrl->SetToolTip(tip);
}

void SpinInput::Rescale()
{
    SetFont(Label::Body_12);
    text_ctrl->SetFont(Label::Body_14);
    text_ctrl->InvalidateBestSize();
    wxSize text_size = text_ctrl->GetSize();
    text_size.SetHeight(text_ctrl->GetBestSize().GetHeight());
    text_ctrl->SetSize(text_size);

    button_inc->Rescale();
    button_dec->Rescale();
    messureSize();
    Refresh();
}

bool SpinInput::Enable(bool enable)
{
    bool result = text_ctrl->Enable(enable) && wxWindow::Enable(enable);
    if (result) {
        wxCommandEvent e(EVT_ENABLE_CHANGED);
        e.SetEventObject(this);
        GetEventHandler()->ProcessEvent(e);
        text_ctrl->SetBackgroundColour(Slic3r::GUI::settings_panel_background(this, background_color.colorForStates(state_handler.states())));
        text_ctrl->SetForegroundColour(text_color.colorForStates(state_handler.states()));
        button_inc->Enable(enable);
        button_dec->Enable(enable);
    }
    return result;
}

void SpinInput::paintEvent(wxPaintEvent& evt)
{
    wxPaintDC dc(this);
    Slic3r::GUI::paint_parameter_control(*this, dc, [this](wxDC& target) { render(target); });
}

/*
 * Here we do the actual rendering. I put it in a separate
 * method so that it can work no matter what type of DC
 * (e.g. wxPaintDC or wxClientDC) is used.
 */
void SpinInput::render(wxDC& dc)
{
    const wxColour previous_background = text_ctrl->GetBackgroundColour();
    renderInput(dc, text_ctrl, text_color.colorForStates(state_handler.states()));
    if (text_ctrl->GetBackgroundColour() != previous_background) {
        button_inc->Refresh(false);
        button_dec->Refresh(false);
    }
    int    states = state_handler.states();
    wxSize size = GetSize();
    auto label = GetLabel();
    if (!label.IsEmpty()) {
        const int inset = Slic3r::GUI::in_process_parameter_list(this) ? FromDIP(Slic3r::GUI::process_input_unit_inset) : 5;
        const wxPoint pt(size.x - labelSize.x - inset, (size.y - labelSize.y) / 2);
        dc.SetFont(GetFont());
        dc.SetTextForeground(inputTextColour(label_color.colorForStates(states)));
        dc.DrawText(label, pt);
    }
}

void SpinInput::messureSize()
{
    wxSize size = GetSize();
    wxSize textSize = text_ctrl->GetSize();
    textSize.y = text_ctrl->GetBestSize().y;

    // Derive height from the current font instead of retaining the previous
    // monitor's physical height, so repeated DPI transitions stay idempotent.
    size.y = Slic3r::GUI::single_line_input_height(*this, textSize.y);
    StaticBox::SetSize(size);
    SetMinSize(wxSize(GetMinWidth(), size.y));

    const int button_x = FromDIP(3);
    const int button_width = FromDIP(15);
    const int editor_y = (size.y - textSize.y) / 2;
    const int upper_height = textSize.y / 2;
    wxClientDC dc(this);
    dc.SetFont(GetFont());
    labelSize  = dc.GetMultiLineTextExtent(GetLabel());
    textSize.x = size.x - labelSize.x - button_width - FromDIP(16);
    text_ctrl->SetSize(textSize);
    text_ctrl->SetPosition({FromDIP(6) + button_width, editor_y});
    button_inc->SetSize(button_x, editor_y, button_width, upper_height);
    button_dec->SetSize(button_x, editor_y + upper_height, button_width, textSize.y - upper_height);
}

Button *SpinInput::createButton(bool inc)
{
    auto* btn = new SpinArrowButton(this, *text_ctrl, inc);
    btn->Bind(wxEVT_LEFT_DOWN, [=](auto &e) {
        delta = inc ? 1 : -1;
        SetValue(val + delta);
        text_ctrl->SetFocus();
        if (!btn->HasCapture())
            btn->CaptureMouse();
        delta *= 8;
        timer.Start(100);
        sendSpinEvent();
    });
    btn->Bind(wxEVT_LEFT_DCLICK, [=](auto &e) {
        delta = inc ? 1 : -1;
        if (!btn->HasCapture())
            btn->CaptureMouse();
        btn->Refresh(false);
        SetValue(val + delta);
        sendSpinEvent();
    });
    btn->Bind(wxEVT_LEFT_UP, [=](auto &e) {
        if (btn->HasCapture())
            btn->ReleaseMouse();
        timer.Stop();
        text_ctrl->SelectAll();
        delta = 0;
    });
    return btn;
}

void SpinInput::onTimer(wxTimerEvent &evnet) {
    if (delta < -1 || delta > 1) {
        delta /= 2;
        return;
    }
    SetValue(val + delta);
    sendSpinEvent();
}

void SpinInput::onTextChanged(wxCommandEvent& event)
{
    if (!text_updating) {
        long value;
        if (text_ctrl->GetValue().ToLong(&value)) {
            wxCommandEvent e(EVT_SPINCTRL_TEXT, GetId());
            e.SetEventObject(this);
            e.SetInt((int) value);
            e.SetString(text_ctrl->GetValue());
            GetEventHandler()->ProcessEvent(e);
        }
    }
    event.Skip();
}

void SpinInput::onTextLostFocus(wxEvent &event)
{
    timer.Stop();
    for (auto * child : GetChildren())
        if (auto btn = dynamic_cast<Button*>(child))
            if (btn->HasCapture())
                btn->ReleaseMouse();
    wxCommandEvent e;
    onTextEnter(e);
    // pass to outer
    event.SetId(GetId());
    ProcessEventLocally(event);
    event.Skip();
}

void SpinInput::onTextEnter(wxCommandEvent &event)
{
    long value;
    if (!text_ctrl->GetValue().ToLong(&value)) { value = val; }
    int normalized = (int)value;
    if (normalized < min) normalized = min;
    else if (normalized > max) normalized = max;
    bool value_changed = normalized != val;
    if (normalized != val || text_ctrl->GetValue() != wxString::FromDouble(normalized)) {
        SetValue(value);
        if (value_changed)
            sendSpinEvent();
    }
    event.SetId(GetId());
    ProcessEventLocally(event);
}

void SpinInput::mouseWheelMoved(wxMouseEvent &event)
{
    auto delta = event.GetWheelRotation() < 0 ? 1 : -1;
    SetValue(val + delta);
    sendSpinEvent();
    text_ctrl->SetFocus();
}

void SpinInput::keyPressed(wxKeyEvent &event)
{
    switch (event.GetKeyCode()) {
    case WXK_UP:
    case WXK_DOWN:
        long value;
        if (!text_ctrl->GetValue().ToLong(&value)) { value = val; }
        if (event.GetKeyCode() == WXK_DOWN && value > min) {
            --value;
        } else if (event.GetKeyCode() == WXK_UP && value + 1 < max) {
            ++value;
        }
        if (value != val) {
            SetValue(value);
            sendSpinEvent();
        }
        break;
    default: event.Skip(); break;
    }
}

void SpinInput::sendSpinEvent()
{
    wxCommandEvent event(wxEVT_SPINCTRL, GetId());
    event.SetEventObject(this);
    GetEventHandler()->ProcessEvent(event); 
}
