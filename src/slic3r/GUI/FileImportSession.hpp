#pragma once

#include <wx/window.h>
#include <wx/weakref.h>

#include <functional>
#include <utility>

namespace Slic3r::GUI {

// Progress updates pump the event loop while an importer still owns dialogs,
// project snapshots and model data. Keep the frame alive until they unwind.
class FileImportSession final : public wxEvtHandler
{
public:
    class Scope
    {
    public:
        Scope(FileImportSession& session, wxWindow& frame, std::function<void()> cancel = {})
            : m_session(session)
        {
            if (!session.m_frame) {
                session.m_frame = &frame;
                frame.Bind(wxEVT_CLOSE_WINDOW, &FileImportSession::on_close, &session);
            }
            ++session.m_depth;
            m_previous = std::exchange(session.m_cancel, std::move(cancel));
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

        ~Scope()
        {
            m_session.m_cancel = std::move(m_previous);
            if (--m_session.m_depth == 0)
                m_session.finish();
        }

    private:
        FileImportSession& m_session;
        std::function<void()> m_previous;
    };

    bool closing() const { return m_closing; }

private:
    void on_close(wxCloseEvent& event)
    {
        if (event.CanVeto())
            event.Veto();
        if (m_closing)
            return;
        m_closing = true;
        if (m_cancel)
            m_cancel();
    }

    void detach()
    {
        if (m_frame)
            m_frame->Unbind(wxEVT_CLOSE_WINDOW, &FileImportSession::on_close, this);
        m_frame = nullptr;
    }

    void finish()
    {
        if (!m_closing) {
            detach();
            return;
        }

        // Keep intercepting repeated requests until the next event turn.
        // Queue on this handler so destroying the plater drops the callback.
        CallAfter([this] {
            if (m_depth != 0 || !m_closing)
                return;
            wxWindow* frame = m_frame.get();
            detach();
            m_closing = false;
            // Run the normal save/exit checks. A veto leaves imports enabled.
            if (frame && !frame->IsBeingDeleted())
                frame->Close();
        });
    }

    wxWeakRef<wxWindow> m_frame;
    std::function<void()> m_cancel;
    unsigned m_depth = 0;
    bool m_closing = false;
};

} // namespace Slic3r::GUI
