#pragma once

#include <functional>
#include <wx/dc.h>
#include <wx/window.h>

namespace Slic3r::GUI::PopupListStyle {

inline constexpr int outer_inset = 8;
inline constexpr int text_inset = 8;
inline constexpr int minimum_row_height = 32;
inline constexpr int frame_radius = 6;
inline constexpr int scrollbar_width = 4;
inline constexpr int scrollbar_gap = 9;
inline constexpr int anchor_gap = 8;

struct Scrollbar {
    wxRect track;
    wxRect thumb;
};

wxRect Viewport(const wxWindow& dpi, wxSize size, int header_height = 0);
Scrollbar ScrollbarRects(const wxWindow& dpi, const wxRect& viewport, int content_height, int scroll);
wxRect RowBounds(const wxWindow& dpi, const wxRect& viewport, const Scrollbar& scrollbar);
int ScrollForThumb(const Scrollbar& scrollbar, int content_height, int thumb_top);

wxFont ListFont(const wxWindow& dpi, wxFont font);
wxColour TextColour();
wxColour HoverColour(bool pressed = false);
wxColour SelectionColour();
void Shape(wxWindow& window, double radius);
void PaintFrame(wxDC& dc, const wxWindow& window, const wxWindow& dpi, double radius,
                const wxColour& fill = wxNullColour, const wxColour& border = wxNullColour,
                bool composite_corners = false);
void PaintRow(wxDC& dc, const wxWindow& dpi, const wxRect& row, const wxColour& colour, const wxColour& border = wxNullColour);
void PaintThumb(wxDC& dc, const wxRect& thumb);

#ifdef __WXMSW__
bool EnableRoundedPopup(wxWindow& window, bool enabled);
bool PresentRoundedPopup(wxWindow& window, double radius, const std::function<void(wxDC&)>& draw);

class LightPopupShadow
{
public:
    LightPopupShadow() = default;
    ~LightPopupShadow();

    LightPopupShadow(const LightPopupShadow&) = delete;
    LightPopupShadow& operator=(const LightPopupShadow&) = delete;

    void Sync(const wxWindow& window, double radius, bool attention = false);
    void Hide();

private:
    WXHWND m_layer = nullptr;
    wxSize m_size;
    wxPoint m_origin;
    int m_blur = 0;
    int m_offset = 0;
    double m_radius = 0;
    bool m_dark = false;
    bool m_attention = false;
};
#endif

} // namespace Slic3r::GUI::PopupListStyle
