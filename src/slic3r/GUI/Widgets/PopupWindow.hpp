#ifndef slic3r_GUI_PopupWindow_hpp_
#define slic3r_GUI_PopupWindow_hpp_

#include <vector>

#include <wx/colour.h>
#include <wx/gdicmn.h>
#include <wx/popupwin.h>

class wxDC;
class wxGCDC;
class wxGraphicsContext;

class PopupWindow : public wxPopupTransientWindow
{
public:
    PopupWindow() {}

    ~PopupWindow();

    PopupWindow(wxWindow *parent, int style = wxBORDER_NONE)
        { Create(parent, style); }
    
    bool Create(wxWindow *parent, int flags = wxBORDER_NONE);

protected:
    virtual bool ShouldDismissOnTopWindowDeactivate() { return true; }

private:
#if defined(__WXGTK__) || defined(__WXOSX__)
    void topWindowActiavate(wxActivateEvent &event);
#endif
};

namespace Slic3r::GUI {

enum class NozzleMenuAnchor { BesideCard, BelowTrigger };
enum class NozzleMenuRow { Diameter, Type, Empty };

void fill_nozzle_rounded_rect(wxGraphicsContext &graphics, const wxRect &rect,
                                    const wxColour &color, int radius);

void paint_nozzle_rounded_surface(wxGCDC &dc, const wxRect &rect, const wxColour &fill,
                                         const wxColour &border, int stroke, int radius);

struct NozzleMenuLayout
{
    wxRect bounds;
    wxRect diameters;
    bool types_on_right = true;
    int padding = 0;
    int row_height = 0;
    int panel_gap = 0;
    int panel_radius = 0;
    int row_radius = 0;
    int stroke = 0;
    int diameter_text_inset = 0;
    int type_text_inset = 0;
    int mark_inset = 0;
    int arrow_height = 0;
    int type_width = 0;
    double scale = 1.0;

    void position(const wxWindow &dpi, const wxRect &anchor, const wxRect &work,
                  const std::vector<int> &type_counts, bool show_empty, NozzleMenuAnchor placement,
                  int diameter_label_width, int type_label_width);

    wxRect type_panel(int diameter, int count) const;
    wxRect type_bridge(int diameter, const wxRect &types) const;

    wxRect item_rect(const wxRect &panel, int row) const;

    int hit(const wxRect &panel, int count, const wxPoint &pos) const;

    void shape(wxPopupWindow &window, const wxRect &types, const wxRect &bridge) const;

private:
    int panel_height(int count) const;
    int type_top(int diameter) const;
};

wxColour nozzle_menu_background(bool is_dark);

class NozzleMenuPainter
{
public:
    NozzleMenuPainter(wxGCDC &dc, const NozzleMenuLayout &layout, bool is_dark);

    void panel(const wxRect &rect);

    void row(const wxRect &rect, const wxString &label, NozzleMenuRow kind, bool selected, bool hovered, bool enabled);
    void draw_labels(wxDC &paint);

private:
    struct RowLabel {
        wxRect rect;
        wxString text;
        wxColour color;
    };

    wxGCDC &m_dc;
    std::vector<RowLabel> m_labels;
    const NozzleMenuLayout &m_layout;
    bool m_dark;
    wxColour m_background, m_border, m_text, m_disabled, m_accent, m_accent_fill, m_hover, m_arrow_color;
};

} // namespace Slic3r::GUI

#endif // !slic3r_GUI_PopupWindow_hpp_
