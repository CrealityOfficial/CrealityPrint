#pragma once

#include <wx/dialog.h>

#ifdef __WXMSW__
#include <wx/app.h>
#include <wx/msw/wrapwin.h>

namespace Slic3r::GUI {

// wxMSW can create a dialog before its parent is shown. In that case the
// wx parent exists but there is no native owner to group or minimize with.
inline void ensure_dialog_owner(wxDialog& dialog)
{
    if (dialog.HasFlag(wxDIALOG_NO_PARENT))
        return;

    const HWND hwnd = dialog.GetHandle();
    if (!::GetWindow(hwnd, GW_OWNER)) {
        auto* parent = dialog.GetParent() ? wxGetTopLevelParent(dialog.GetParent()) : wxTheApp->GetTopWindow();
        if (!parent || parent == &dialog || parent->IsBeingDeleted() || !parent->IsShown())
            return;

        const HWND owner = parent->GetHandle();
        if (!owner || ::GetAncestor(owner, GA_ROOTOWNER) == hwnd)
            return;
        ::SetWindowLongPtr(hwnd, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
    }

    const LONG_PTR style = ::GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    if (style & WS_EX_APPWINDOW)
        ::SetWindowLongPtr(hwnd, GWL_EXSTYLE, style & ~WS_EX_APPWINDOW);
}

} // namespace Slic3r::GUI
#endif
