#ifndef TEXTINPUTCTRL_H
#define TEXTINPUTCTRL_H

#include <wx/textctrl.h>
#include "StaticBox.hpp"

class TextInputCtrl : public wxNavigationEnabled<StaticBox>
{
public: 
    wxTextCtrl * text_ctrl = nullptr;
    StateColor     text_color;
public:
    TextInputCtrl(wxWindow *     parent,
              int id,
              wxString       text,
              const wxPoint &pos   = wxDefaultPosition,
              const wxSize & size  = wxDefaultSize,
              long           style = wxBORDER_NONE);

public:   
    bool Enable(bool enable = true);
    void paintEvent(wxPaintEvent& evt);
    void Rescale();
    void OnSize(wxSizeEvent& event);
    int GetContentHeight() const;
    bool ShouldScrollText(const wxWindow& source) const;

private:
    wxWindow* m_scrollbar = nullptr;

    DECLARE_EVENT_TABLE()
};

#endif // !slic3r_GUI_TextInput_hpp_
