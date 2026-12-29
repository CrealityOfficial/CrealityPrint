#pragma once

#include "StyledDialog.hpp"

namespace Slic3r::GUI {

// Native downloads share the same layout. The caller owns the transfer,
// cancellation and notification lifecycle.
class DownloadStatusDialog : public StyledDialog
{
protected:
    DownloadStatusDialog(wxWindow* parent, const wxString& title, long style);
    void SetDownloadStatus(const wxString& target, const wxString& status, int percent);
    void RefreshDownloadTheme();
    void on_dpi_changed(const wxRect&) override;

    wxBoxSizer* m_body;
    ::ProgressBar* m_bar;
    Button* m_cancel;

private:
    void FitDownloadText();

    wxStaticText* m_target_text;
    wxStaticText* m_status_text;
    wxString m_target;
    wxString m_status;
};

} // namespace Slic3r::GUI
