#include "wx/wxprec.h"
#include "DialogWindow.hpp"

#ifndef WX_PRECOMP
#include "wx/utils.h"
#include "wx/frame.h"
#include "wx/button.h"
#include "wx/stattext.h"
#include "wx/sizer.h"
#include "wx/event.h"
#include "wx/gauge.h"
#include "wx/intl.h"
#include "wx/dcclient.h"
#include "wx/timer.h"
#include "wx/settings.h"
#include "wx/app.h"
#endif

#include "../GUI.hpp"
#include "../GUI_App.hpp"
#include "../I18N.hpp"
#include "ProgressDialog.hpp"
#include "DialogScroll.hpp"
#include "wx/evtloop.h"
#include "Label.hpp"
#ifdef __WXMSW__
#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/timer.h>
#include <memory>
#endif

// ----------------------------------------------------------------------------
// constants
// ----------------------------------------------------------------------------

#define LAYOUT_MARGIN 12

static const int wxID_SKIP = 32000;

namespace Slic3r { namespace GUI {
#ifdef __WXMSW__
namespace {
// The themed Windows gauge ignores colour changes and animates from the
// previous value. Keep its range, accessibility and taskbar state, but paint
// the reported value immediately, even if the next export step takes a while.
class DialogGauge final : public wxGauge
{
public:
    DialogGauge(wxWindow* parent, int range, const wxSize& size, long style)
        : wxGauge(parent, wxID_ANY, range, wxDefaultPosition, size, style)
    {
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, &DialogGauge::paint, this);
        m_animation.Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
            if (IsShownOnScreen())
                Refresh(false);
            else
                m_animation.Stop();
        });
    }

    void SetValue(int value) override
    {
        const bool changed = m_animation.IsRunning() || GetValue() != value;
        m_animation.Stop();
        wxGauge::SetValue(value);
        if (changed)
            Refresh(false);
    }

    void SetRange(int range) override
    {
        wxGauge::SetRange(range);
        Refresh(false);
    }

    void Pulse() override
    {
        wxGauge::Pulse();
        if (!m_animation.IsRunning()) {
            m_animation.Start(40);
            Refresh(false);
        }
    }

private:
    void paint(wxPaintEvent&)
    {
        wxAutoBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(GetParent()->GetBackgroundColour()));
        dc.Clear();
        const wxSize size = GetClientSize();
        if (size.x <= 0 || size.y <= 0)
            return;
        std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::CreateFromUnknownDC(dc));
        if (!gc)
            return;
        const double radius = 0.5 * size.y;
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(GetBackgroundColour()));
        gc->DrawRoundedRectangle(0, 0, size.x, size.y, radius);

        double x = 0;
        double width = size.x * std::clamp(double(GetValue()) / std::max(1, GetRange()), 0.0, 1.0);
        if (m_animation.IsRunning()) {
            width = 0.25 * size.x;
            x = (size.x - width) * std::abs(double(::GetTickCount64() % 1600) / 800.0 - 1.0);
        }
        if (width > 0) {
            gc->SetBrush(wxBrush(GetForegroundColour()));
            gc->DrawRoundedRectangle(x, 0, width, size.y, std::min(radius, 0.5 * width));
        }
    }

    wxTimer m_animation;
};
} // namespace
#endif

void ProgressDialog::Init()
{
    // we may disappear at any moment, let the others know about it
    SetExtraStyle(GetExtraStyle() | wxWS_EX_TRANSIENT);

    // Initialize all our members that we always use (even when we don't
    // create a valid window in this class).

    m_pdStyle   = 0;
    m_parentTop = NULL;

    m_gauge   = NULL;
    m_msg     = NULL;
    m_elapsed = m_estimated = m_remaining = NULL;

    m_state   = Uncancelable;
    m_maximum = 0;

    m_timeStart = wxGetCurrentTime();
    m_timeStop  = (unsigned long) -1;
    m_break     = 0;

    m_skip = false;

    m_btnSkip  = NULL;

    m_display_estimated = m_last_timeupdate = m_ctdelay = 0;

    m_delay = 3;

    m_tempEventLoop = NULL;

    long window_style = wxDEFAULT_DIALOG_STYLE;
#ifdef __WXOSX__
    // Keep the modeless progress dialog above its disabled parent window.
    window_style |= wxFRAME_FLOAT_ON_PARENT;
#endif
    SetWindowStyle(window_style);
}

ProgressDialog::ProgressDialog() : DialogWindow() { Init(); }

ProgressDialog::ProgressDialog(const wxString &title, const wxString &message, int maximum, wxWindow *parent, int style, bool adaptive) : DialogWindow()
{
    m_adaptive = adaptive;
    Init();
    Create(title, message, maximum, parent, style);
}

void ProgressDialog::SetTopParent(wxWindow *parent)
{
    m_parent    = parent;
    m_parentTop = parent;
}

void ProgressDialog::FormatString(const wxString& title)
{
    m_message = title;
    const int width = FromDIP(360);
    const int limit = FromDIP(m_adaptive ? 150 : 240);
    wxClientDC dc(m_msg);
    dc.SetFont(m_msg->GetFont());
    wxString wrapped;
    auto extent = ::Label::split_lines(dc, width - FromDIP(4), title, wrapped);
    int text_width = width;
#ifndef __WXMSW__
    if (extent.y + FromDIP(2) > limit) {
        text_width -= wxSystemSettings::GetMetric(wxSYS_VSCROLL_X, this);
        extent = ::Label::split_lines(dc, text_width - FromDIP(4), title, wrapped);
    }
#endif
    const int height = std::max(dc.GetCharHeight(), extent.y) + FromDIP(2);
    m_msg->SetLabelText(wrapped);
    m_msg->SetMinSize(wxSize(text_width, height));
    m_msg_scrolledWindow->SetMinSize(wxSize(width, std::min(limit, height)));
    m_msg_scrolledWindow->SetVirtualSize(text_width, height);
    m_msg_scrolledWindow->Scroll(0, 0);
    Fit();
    Layout();
    m_msg_scrolledWindow->Layout();
}

bool ProgressDialog::Create(const wxString &title, const wxString &message, int maximum, wxWindow *parent, int style)
{
    SetTopParent(parent);
    m_pdStyle = style;
    if (!wxDialog::Create(m_parentTop, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, GetWindowStyle()))
        return false;
    SetFont(wxGetApp().normal_font());
    SetBackgroundColour(DialogStyle::Surface());
    SetMaximum(maximum);
    EnsureActiveEventLoopExists();
    m_state = HasPDFlag(wxPD_CAN_ABORT) ? Continue : Uncancelable;
    Bind(wxEVT_CLOSE_WINDOW, &ProgressDialog::OnClose, this);

    auto* layout = new wxBoxSizer(wxVERTICAL);
    auto* body = new wxBoxSizer(wxVERTICAL);
    m_msg_scrolledWindow = new DialogStyle::ScrollView(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL | wxBORDER_NONE);
    m_msg_scrolledWindow->SetScrollRate(0, FromDIP(8));
    m_msg_scrolledWindow->SetBackgroundColour(DialogStyle::Surface());
    m_msg = new wxStaticText(m_msg_scrolledWindow, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE);
    m_msg->SetFont(::Label::Body_14);
    m_msg->SetForegroundColour(DialogStyle::Text());
    m_msg->SetBackgroundColour(DialogStyle::Surface());
    auto* text = new wxBoxSizer(wxVERTICAL);
    text->Add(m_msg, 0, wxEXPAND);
    m_msg_scrolledWindow->SetSizer(text);
    body->Add(DialogStyle::ScrollArea(*m_msg_scrolledWindow), 0, wxEXPAND);

    // Keep the native gauge for indeterminate pulses and taskbar progress.
    if (!HasPDFlag(wxPD_NO_PROGRESS)) {
        const int gauge_style = wxGA_HORIZONTAL | wxGA_PROGRESS | (HasPDFlag(wxPD_SMOOTH) ? wxGA_SMOOTH : 0);
#ifdef __WXMSW__
        m_gauge = new DialogGauge(this, m_maximum, FromDIP(wxSize(360, 8)), gauge_style);
#else
        m_gauge = new wxGauge(this, wxID_ANY, m_maximum, wxDefaultPosition, FromDIP(wxSize(360, 8)), gauge_style);
#endif
        m_gauge->SetForegroundColour(wxColour("#1FCA63"));
        m_gauge->SetBackgroundColour(DialogStyle::Divider());
        m_gauge->SetValue(0);
        body->Add(m_gauge, 0, wxEXPAND | wxTOP, FromDIP(14));
    }
    layout->Add(body, 1, wxEXPAND | wxALL, FromDIP(20));
    if (HasPDFlag(wxPD_CAN_ABORT)) {
        auto* footer = new wxPanel(this);
        DialogStyle::StyleFooter(*footer);
        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        actions->AddStretchSpacer();
        m_button_cancel = new Button(footer, _L("Cancel"), wxEmptyString, 0, 0, wxID_CANCEL);
        DialogStyle::StyleAction(*m_button_cancel);
        m_button_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent& event) { OnCancel(event); });
        actions->Add(m_button_cancel, 0, wxALIGN_CENTER_VERTICAL);
        DialogStyle::SetFooterActions(*footer, actions, 12);
        layout->Add(footer, 0, wxEXPAND);
    }
    SetSizer(layout);
    FormatString(message);
    Centre(wxCENTER_FRAME | wxBOTH);
    Show();
#ifdef __WXOSX__
    Raise();
#endif
    Update();
    return true;
}

void ProgressDialog::UpdateTimeEstimates(int value, unsigned long &elapsedTime, unsigned long &estimatedTime, unsigned long &remainingTime)
{
    unsigned long elapsed = wxGetCurrentTime() - m_timeStart;
    if (value != 0 && (m_last_timeupdate < elapsed || value == m_maximum)) {
        m_last_timeupdate       = elapsed;
        unsigned long estimated = m_break + (unsigned long) (((double) (elapsed - m_break) * m_maximum) / ((double) value));
        if (estimated > m_display_estimated && m_ctdelay >= 0) {
            ++m_ctdelay;
        } else if (estimated < m_display_estimated && m_ctdelay <= 0) {
            --m_ctdelay;
        } else {
            m_ctdelay = 0;
        }
        if (m_ctdelay >= m_delay             // enough confirmations for a higher value
            || m_ctdelay <= (m_delay * -1)   // enough confirmations for a lower value
            || value == m_maximum            // to stay consistent
            || elapsed > m_display_estimated // to stay consistent
            || (elapsed > 0 && elapsed < 4)  // additional updates in the beginning
        ) {
            m_display_estimated = estimated;
            m_ctdelay           = 0;
        }
    }

    if (value != 0) {
        long display_remaining = m_display_estimated - elapsed;
        if (display_remaining < 0) { display_remaining = 0; }

        estimatedTime = m_display_estimated;
        remainingTime = display_remaining;
    }

    elapsedTime = elapsed;
}

// static
wxString ProgressDialog::GetFormattedTime(unsigned long timeInSec)
{
    wxString timeAsHMS;

    if (timeInSec == (unsigned long) -1) {
        timeAsHMS = wxGetTranslation("Unknown");
    } else {
        unsigned hours   = timeInSec / 3600;
        unsigned minutes = (timeInSec % 3600) / 60;
        unsigned seconds = timeInSec % 60;
        timeAsHMS.Printf("%u:%02u:%02u", hours, minutes, seconds);
    }

    return timeAsHMS;
}

void ProgressDialog::EnsureActiveEventLoopExists()
{
    if (!wxEventLoopBase::GetActive()) {
        m_tempEventLoop = new wxEventLoop;
        wxEventLoop::SetActive(m_tempEventLoop);
    }
}

wxStaticText *ProgressDialog::CreateLabel(const wxString &text, wxSizer *sizer)
{
    wxStaticText *label = new wxStaticText(this, wxID_ANY, text);
    wxStaticText *value = new wxStaticText(this, wxID_ANY, wxGetTranslation("unknown"));

    // select placement most native or nice on target GUI
#if defined(__WXMSW__) || defined(__WXMAC__) || defined(__WXGTK20__)
    // value and time centered in one row
    sizer->Add(label, 1, wxALIGN_RIGHT | wxTOP | wxRIGHT, LAYOUT_MARGIN);
    sizer->Add(value, 1, wxALIGN_LEFT | wxTOP, LAYOUT_MARGIN);
#else
    // value and time to the right in one row
    sizer->Add(label);
    sizer->Add(value, 0, wxLEFT, LAYOUT_MARGIN);
#endif

    return value;
}

// ----------------------------------------------------------------------------
// ProgressDialog operations
// ----------------------------------------------------------------------------

bool ProgressDialog::Update(int value, const wxString &newmsg, bool *skip)
{
    if (!DoBeforeUpdate(skip)) return false;

    wxCHECK_MSG(m_msg || m_gauge, false, "dialog should be fully created");

#ifdef __WXMSW__
    value /= m_factor;
#endif // __WXMSW__

    wxASSERT_MSG(value <= m_maximum, wxT("invalid progress value"));
    if (m_gauge)
        m_gauge->SetValue(value);

    UpdateMessage(newmsg);

    if ((m_elapsed || m_remaining || m_estimated) && (value != 0)) {
        unsigned long elapsed;
        unsigned long display_remaining;

        UpdateTimeEstimates(value, elapsed, m_display_estimated, display_remaining);

        SetTimeLabel(elapsed, m_elapsed);
        SetTimeLabel(m_display_estimated, m_estimated);
        SetTimeLabel(display_remaining, m_remaining);
    }

    if (value == m_maximum) {
        if (m_state == Finished) {
            // ignore multiple calls to Update(m_maximum): it may sometimes be
            // troublesome to ensure that Update() is not called twice with the
            // same value (e.g. because of the rounding errors) and if we don't
            // return now we're going to generate asserts below
            return true;
        }

        // so that we return true below and that out [Cancel] handler knew what
        // to do
        m_state = Finished;
        if (!HasPDFlag(wxPD_AUTO_HIDE)) {
            EnableClose();
            DisableSkip();
#if defined(__WXMSW__) && !defined(__WXUNIVERSAL__)
            EnableCloseButton();
#endif // __WXMSW__

            if (newmsg.empty()) {
                // also provide the finishing message if the application didn't
                FormatString(wxGetTranslation("Done."));
            }

            // allow the window to repaint:
            // NOTE: since we yield only for UI events with this call, there
            //       should be no side-effects
            wxEventLoopBase::GetActive()->YieldFor(wxEVT_CATEGORY_UI | wxEVT_CATEGORY_USER_INPUT);

            // NOTE: this call results in a new event loop being created
            //       and to a call to ProcessPendingEvents() (which may generate
            //       unwanted re-entrancies).
            (void) ShowModal();
        } else // auto hide
        {
            Hide();
        }
    } else // not at maximum yet
    {
        DoAfterUpdate();
    }

    // update the display in case yielding above didn't do it
    Update();

    return m_state != Canceled;
}

bool ProgressDialog::Pulse(const wxString &newmsg, bool *skip)
{
    if (!DoBeforeUpdate(skip)) return false;

    wxCHECK_MSG(m_msg || m_gauge, false, "dialog should be fully created");

    // show a bit of progress
    if (m_gauge) m_gauge->Pulse();

    UpdateMessage(newmsg);

    if (m_elapsed || m_remaining || m_estimated) {
        unsigned long elapsed = wxGetCurrentTime() - m_timeStart;

        SetTimeLabel(elapsed, m_elapsed);
        SetTimeLabel((unsigned long) -1, m_estimated);
        SetTimeLabel((unsigned long) -1, m_remaining);
    }

    DoAfterUpdate();

    return m_state != Canceled;
}

bool ProgressDialog::WasCanceled() const { return m_state == Canceled; }

bool ProgressDialog::DoBeforeUpdate(bool *skip)
{
    // we have to yield because not only we want to update the display but
    // also to process the clicks on the cancel and skip buttons
    // NOTE: using YieldFor() this call shouldn't give re-entrancy problems
    //       for event handlers not interested to UI/user-input events.
    wxEventLoopBase::GetActive()->YieldFor(wxEVT_CATEGORY_UI | wxEVT_CATEGORY_USER_INPUT);

    Update();

    if (m_skip && skip && !*skip) {
        *skip  = true;
        m_skip = false;
        EnableSkip();
    }

    return m_state != Canceled;
}

void ProgressDialog::DoAfterUpdate()
{
    // allow the window to repaint:
    // NOTE: since we yield only for UI events with this call, there
    //       should be no side-effects
    wxEventLoopBase::GetActive()->YieldFor(wxEVT_CATEGORY_UI | wxEVT_CATEGORY_USER_INPUT);
}

void ProgressDialog::Resume()
{
    m_state   = Continue;
    m_ctdelay = m_delay; // force an update of the elapsed/estimated/remaining time
    m_break += wxGetCurrentTime() - m_timeStop;

    EnableAbort();
    EnableSkip();
    m_skip = false;
}

int ProgressDialog::GetValue() const
{
    wxCHECK_MSG(m_gauge, -1, "dialog should be fully created");

    return m_gauge->GetValue();
}

int ProgressDialog::GetRange() const { return m_maximum; }

wxString ProgressDialog::GetMessage() const { return m_message; }

void ProgressDialog::SetRange(int maximum)
{
    wxCHECK_RET(m_gauge, "dialog should be fully created");

    wxCHECK_RET(maximum > 0, "Invalid range");

    m_gauge->SetRange(maximum);

    SetMaximum(maximum);
}

void ProgressDialog::SetMaximum(int maximum)
{
    m_maximum = maximum;

#if defined(__WXMSW__)
    // we can't have values > 65,536 in the progress control under Windows, so
    // scale everything down
    m_factor = m_maximum / 65536 + 1;
    m_maximum /= m_factor;
#endif // __WXMSW__
}

bool ProgressDialog::WasCancelled() const { return HasPDFlag(wxPD_CAN_ABORT) && m_state == Canceled; }

bool ProgressDialog::WasSkipped() const { return HasPDFlag(wxPD_CAN_SKIP) && m_skip; }

// static
void ProgressDialog::SetTimeLabel(unsigned long val, wxStaticText *label)
{
    if (label) {
        wxString s;

        if (val != (unsigned long) -1) {
            s = GetFormattedTime(val);
        } else {
            s = wxGetTranslation("Unknown");
        }

        if (s != label->GetLabel()) label->SetLabel(s);
    }
}

// ----------------------------------------------------------------------------
// event handlers
// ----------------------------------------------------------------------------

void ProgressDialog::OnCancel(wxCommandEvent &event)
{
    if (m_state == Finished) {
        // this means that the count down is already finished and we're being
        // shown as a modal dialog - so just let the default handler do the job
        event.Skip();
    } else {
        // request to cancel was received, the next time Update() is called we
        // will handle it
        m_state = Canceled;

        // update the buttons state immediately so that the user knows that the
        // request has been noticed
        DisableAbort();
        DisableSkip();

        OnCancel();

        // save the time when the dialog was stopped
        m_timeStop = wxGetCurrentTime();
    }
}

void ProgressDialog::OnSkip(wxCommandEvent &WXUNUSED(event))
{
    DisableSkip();
    m_skip = true;
}

void ProgressDialog::OnClose(wxCloseEvent &event)
{
    if (m_state == Uncancelable) {
        // can't close this dialog
        event.Veto();
    } else if (m_state == Finished) {
        // let the default handler close the window as we already terminated
        event.Skip();
    } else {
        // next Update() will notice it
        m_state = Canceled;
        DisableAbort();
        DisableSkip();
        OnCancel();

        m_timeStop = wxGetCurrentTime();
    }
}

// ----------------------------------------------------------------------------
// destruction
// ----------------------------------------------------------------------------

ProgressDialog::~ProgressDialog()
{
    if (m_tempEventLoop) {
        // If another event loop has been installed as active during the life
        // time of this object, we shouldn't deactivate it, but we also can't
        // delete our m_tempEventLoop in this case because it risks leaving the
        // new event loop with a dangling pointer, which it will set back as
        // the active loop when it exits, resulting in a crash. So we have no
        // choice but to just leak this pointer then, which is, of course, bad
        // and usually easily avoidable by just destroying the progress dialog
        // sooner, so warn the programmer about it.
        wxCHECK_RET(wxEventLoopBase::GetActive() == m_tempEventLoop, "current event loop must not be changed during "
                                                                     "ProgressDialog lifetime");

        wxEventLoopBase::SetActive(NULL);
        delete m_tempEventLoop;
    }
}

void ProgressDialog::EnableSkip(bool enable)
{
    if (HasPDFlag(wxPD_CAN_SKIP)) {
        if (m_btnSkip) m_btnSkip->Enable(enable);
    }
}

void ProgressDialog::EnableAbort(bool enable)
{
    if (m_button_cancel)
        m_button_cancel->Enable(enable);
}

void ProgressDialog::EnableClose()
{
    if (m_button_cancel) {
        m_button_cancel->Enable();
        m_button_cancel->SetLabel(_L("Close"));
        Layout();
    }
}

void ProgressDialog::UpdateMessage(const wxString &newmsg)
{
    if (!newmsg.empty() && newmsg != m_message) {
        FormatString(newmsg);
        // allow the window to repaint:
        // NOTE: since we yield only for UI events with this call, there
        //       should be no side-effects
        wxEventLoopBase::GetActive()->YieldFor(wxEVT_CATEGORY_UI | wxEVT_CATEGORY_USER_INPUT);
    }
}
}} // namespace Slic3r::GUI
