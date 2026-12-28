#ifndef slic3r_GUI_StaticBox_hpp_
#define slic3r_GUI_StaticBox_hpp_

#include "../wxExtensions.hpp"
#include "StateHandler.hpp"

#include <wx/window.h>

class StaticBox : public wxWindow
{
public:
    StaticBox();

    StaticBox(wxWindow* parent,
             wxWindowID      id        = wxID_ANY,
             const wxPoint & pos       = wxDefaultPosition,
             const wxSize &  size      = wxDefaultSize, 
             long style = 0);

    bool Create(wxWindow* parent,
        wxWindowID      id        = wxID_ANY,
        const wxPoint & pos       = wxDefaultPosition,
        const wxSize &  size      = wxDefaultSize, 
        long style = 0);

    void SetCornerFlags(int flags);
    void SetCornerRadius(double radius);

    void SetBorderWidth(int width);

    void SetBorderColor(StateColor const & color);

    void SetBorderColorNormal(wxColor const &color);

    void SetBackgroundColor(StateColor const &color);

    void SetBackgroundColorNormal(wxColor const &color);

    void SetBackgroundColor2(StateColor const &color);

    int GetState();
    void UseToolbarButtonFeedback();

    static wxColor GetParentBackgroundColor(wxWindow * parent);
    static wxColour disabledInputTextColour();
    static bool drawDisabledInputFrame(wxDC& dc, wxWindow& parent, const wxRect& box, const wxRect& editor_rect);

protected:
    void eraseEvent(wxEraseEvent& evt);

    void paintEvent(wxPaintEvent& evt);

    void render(wxDC& dc);
    void renderToolbarButtonFeedback(wxDC& dc);
    void setToolbarButtonPressed(bool pressed)
    {
        pressed = pressed && IsEnabled();
        if (m_toolbar_pressed == pressed)
            return;
        m_toolbar_pressed = pressed;
        Refresh(false);
    }
    bool usesToolbarButtonFeedback() const { return m_toolbar_feedback; }
    void trackInputStates();
    wxColour inputTextColour(const wxColour& normal) const;
    bool is_light_disabled_settings_input() const;
    void renderInput(wxDC& dc, wxWindow* editor, const wxColour& editor_ink);

    virtual void doRender(wxDC& dc);

protected:
    double radius;
    int          cornerFlags = 0xF;
    int border_width = 1;
    StateHandler state_handler;
    StateColor   border_color;
    StateColor   background_color;
    StateColor   background_color2;

private:
    bool m_toolbar_feedback = false;
    bool m_toolbar_pressed = false;

    DECLARE_EVENT_TABLE()
};

#endif // !slic3r_GUI_StaticBox_hpp_
