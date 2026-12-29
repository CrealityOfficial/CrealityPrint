#ifndef slic3r_GUI_CheckBox_hpp_
#define slic3r_GUI_CheckBox_hpp_

#include "../wxExtensions.hpp"

#include <wx/tglbtn.h>

void BindParameterControlFeedback(wxWindow& window);
void PaintParameterSwitch(wxWindow& window, bool checked, bool half_checked, const wxColour& background);

class CheckBox : public wxBitmapToggleButton
{
public:
    CheckBox(wxWindow* parent, int id = wxID_ANY);
    void SetParameterSwitch();
    void setItemClickedCb(std::function<void()> funcItemClickedCb) { m_funcItemClickedCb = funcItemClickedCb; }

public:
	void SetValue(bool value) override;

	void SetHalfChecked(bool value = true);

	void Rescale();

#ifdef __WXOSX__
    virtual bool Enable(bool enable = true) wxOVERRIDE;
#endif

protected:
#ifdef __WXMSW__
    bool MSWOnDraw(WXDRAWITEMSTRUCT* item) override;
#endif
#ifdef __WXOSX__
    wxBitmap DoGetBitmap(State which) const override;
    void updateBitmap(wxEvent& event);
    bool m_disable = false;
    bool m_hover = false;
    bool m_focus = false;
#endif

private:
    void update();
    void paint(wxDC& dc);
    bool m_parameter_switch = false;
    bool m_half_checked = false;
    std::function<void()> m_funcItemClickedCb = nullptr;
};

#endif // !slic3r_GUI_CheckBox_hpp_
