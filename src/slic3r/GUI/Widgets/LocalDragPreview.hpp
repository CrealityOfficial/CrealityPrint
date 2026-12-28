#pragma once

#include <wx/dcbuffer.h>
#include <wx/weakref.h>
#include <wx/window.h>
#ifdef __WXMSW__
#include <wx/popupwin.h>
#endif
#include <algorithm>

namespace Slic3r::GUI {

// On Windows, isolate the preview from buffered repaints of the overlapping
// scroller and cards. Wayland needs a child for client-controlled positioning.
#ifdef __WXMSW__
using LocalDragPreviewBase = wxPopupWindow;
#else
using LocalDragPreviewBase = wxWindow;
#endif

class LocalDragPreview final : public LocalDragPreviewBase
{
public:
    LocalDragPreview(wxWindow* host, const wxBitmap& bitmap, const wxSize& size)
#ifdef __WXMSW__
        : wxPopupWindow(host, wxBORDER_NONE), m_bitmap(bitmap)
#else
        : wxWindow(host, wxID_ANY, wxDefaultPosition, size, wxBORDER_NONE), m_bitmap(bitmap)
#endif
        , m_preview_size(size)
    {
        Hide();
        SetBackgroundStyle(wxBG_STYLE_PAINT);
        Bind(wxEVT_PAINT, [this](wxPaintEvent&) {
            wxAutoBufferedPaintDC dc(this);
            dc.DrawBitmap(m_bitmap, 0, 0, false);
        });
    }

    bool AcceptsFocus() const override { return false; }
    bool AcceptsFocusFromKeyboard() const override { return false; }

    void Follow(const wxPoint& screen_position)
    {
        wxWindow* host = GetParent();
        const wxPoint cursor = host->ScreenToClient(screen_position);
        const wxSize bounds = host->GetClientSize();
        if (!wxRect(wxPoint(0, 0), bounds).Contains(cursor)) {
            Hide();
            return;
        }

        const int gap = host->FromDIP(12);
        const wxSize size = m_preview_size;
        wxPoint position = cursor + wxPoint(gap, gap);
        // Near the right/bottom edge put the preview on the other side of
        // the pointer, so it remains visible without covering the drop point.
        if (position.x + size.x > bounds.x)
            position.x = cursor.x - gap - size.x;
        if (position.y + size.y > bounds.y)
            position.y = cursor.y - gap - size.y;
        position.x = std::clamp(position.x, 0, std::max(0, bounds.x - size.x));
        position.y = std::clamp(position.y, 0, std::max(0, bounds.y - size.y));
#ifdef __WXMSW__
        // Moving a popup from the primary display to the host monitor can
        // rescale its client area. Keep the snapshot at the source chip size.
        const wxPoint target = host->ClientToScreen(position);
        Move(target);
        if (GetClientSize() != size) {
            SetClientSize(size);
            if (GetScreenPosition() != target)
                Move(target);
            Refresh(false);
        }
#else
        Move(position);
        Raise();
#endif
        Show();
    }

private:
    wxBitmap m_bitmap;
    const wxSize m_preview_size;
};

} // namespace Slic3r::GUI
