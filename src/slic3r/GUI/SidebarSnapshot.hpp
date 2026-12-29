#pragma once

#ifdef __WXMSW__
#include <wx/dcclient.h>
#include <wx/dcmemory.h>
#include <wx/msw/wrapwin.h>
#include <wx/weakref.h>
#include <wx/window.h>

namespace Slic3r::GUI {

// Freeze() uses WM_SETREDRAW on Windows. Keep the last frame in a sibling
// so repainting the workspace cannot expose the background behind the sidebar.
class SidebarSnapshot final
{
public:
    explicit SidebarSnapshot(wxWindow* sidebar) : m_sidebar(sidebar)
    {
        if (!sidebar || sidebar->IsFrozen() || !sidebar->IsShownOnScreen())
            return;

        const wxSize size = sidebar->GetClientSize();
        if (size.x <= 0 || size.y <= 0)
            return;

        wxBitmap frame(size, 24);
        if (!frame.IsOk())
            return;
        {
            wxClientDC source(sidebar);
            wxMemoryDC target(frame);
            if (!target.Blit(wxPoint(0, 0), size, &source, wxPoint(0, 0)))
                return;
        }

        // A visible rectangular HWND invalidates the canvas in the gutters
        // before SetWindowRgn can clip it. Install the mask before first show.
        auto* cover = new wxWindow;
        cover->Hide();
        if (!cover->Create(sidebar->GetParent(), wxID_ANY, sidebar->GetPosition(), size, wxBORDER_NONE)) {
            delete cover;
            return;
        }
        HRGN mask = ::CreateRectRgn(0, 0, 0, 0);
        if (!mask || ::GetWindowRgn(sidebar->GetHandle(), mask) == ERROR ||
            !::SetWindowRgn(cover->GetHandle(), mask, FALSE)) {
            if (mask)
                ::DeleteObject(mask); // SetWindowRgn takes ownership on success.
            cover->Destroy();
            return;
        }
        m_cover = cover;
        cover->DisableFocusFromKeyboard();
        cover->SetBackgroundStyle(wxBG_STYLE_PAINT);
        cover->Bind(wxEVT_PAINT, [cover, frame](wxPaintEvent&) {
            wxPaintDC dc(cover);
            dc.DrawBitmap(frame, 0, 0, false);
        });
        cover->Raise();
        cover->Show();
        cover->Refresh(false);
        cover->Update();
    }

    ~SidebarSnapshot()
    {
        if (!m_cover)
            return;
        m_cover->Hide();
        m_cover->Destroy();
        if (m_sidebar && m_sidebar->IsShownOnScreen() && !m_sidebar->IsFrozen())
            ::RedrawWindow(m_sidebar->GetHandle(), nullptr, nullptr, RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

private:
    wxDECLARE_NO_COPY_CLASS(SidebarSnapshot);
    wxWeakRef<wxWindow> m_sidebar;
    wxWeakRef<wxWindow> m_cover;
};

} // namespace Slic3r::GUI
#endif
