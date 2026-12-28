#pragma once

#include <wx/dataview.h>

namespace Slic3r::GUI::DialogStyle {

wxDataViewListCtrl* CreateList(wxWindow* parent, const wxSize& size = wxDefaultSize, long flags = 0);
int ListRowHeight(const wxDataViewListCtrl& list);
void AppendTextColumn(wxDataViewListCtrl& list, const wxString& label, int width,
                      int flags = wxDATAVIEW_COL_RESIZABLE);

} // namespace Slic3r::GUI::DialogStyle
