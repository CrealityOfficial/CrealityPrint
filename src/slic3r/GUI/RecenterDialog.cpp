#include "RecenterDialog.hpp"
#include "I18N.hpp"
#include "wxExtensions.hpp"

#include <wx/statbmp.h>

namespace Slic3r::GUI {

RecenterDialog::RecenterDialog(wxWindow* parent)
    : MessageDialog(parent, _L("Please home all axes (click ") + _L("Go Home") +
                        _L(") to locate the toolhead's position. This prevents device moving beyond the printable boundary and causing equipment wear."),
                    _L("Confirm"), wxOK | wxCANCEL | wxCANCEL_DEFAULT | wxICON_NONE)
{
    m_icon = "monitor_axis_home_icon";
    logo->SetBitmap(create_scaled_bitmap(m_icon, this, 48, false));
    logo->Show();
    SetButtonLabel(wxID_OK, _L("Go Home"));
    SetButtonLabel(wxID_CANCEL, _L("Close"));
    finalize();
}

} // namespace Slic3r::GUI
