#ifndef slic3r_GUI_RADIOBOX_hpp_
#define slic3r_GUI_RADIOBOX_hpp_

#include "../wxExtensions.hpp"

#include <wx/radiobut.h>
#include <wx/tglbtn.h>

class wxGraphicsContext;
class wxRect2DDouble;

namespace Slic3r { 
namespace GUI {

class StyledRadioButton final : public wxRadioButton
{
public:
    StyledRadioButton(wxWindow* parent, const wxString& label, long style = 0, int minimum_width = 0);

    static constexpr int IndicatorDiameter = 18;
    static void PaintIndicator(wxGraphicsContext& gc, const wxRect2DDouble& bounds, bool selected, bool enabled = true);

#ifdef __WXMSW__
protected:
    wxSize DoGetBestSize() const override;
    bool MSWOnDraw(WXDRAWITEMSTRUCT* item) override;
#endif
};

class RadioBox : public wxBitmapToggleButton
{
public:
    RadioBox(wxWindow *parent);

public:
    void SetValue(bool value) override;
	bool GetValue();
    void SetHovered(bool hovered);
    void Rescale();
    bool Disable() { 
        return wxBitmapToggleButton::Disable(); 
    }
    bool Enable() { 
        return wxBitmapToggleButton::Enable(); 
    }

private:
    void update();

private:
    bool m_hovered = false;
    ScalableBitmap m_on;
    ScalableBitmap m_off;
};

}}



#endif // !slic3r_GUI_CheckBox_hpp_
