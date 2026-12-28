#include "DownloadProgressDialog.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "Jobs/BoostThreadWorker.hpp"
#include "Jobs/PlaterWorker.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ProgressBar.hpp"

#include <wx/hyperlink.h>
#include <wx/sizer.h>
#include <algorithm>

namespace Slic3r::GUI {

DownloadProgressDialog::DownloadProgressDialog(const wxString& title)
    : DownloadStatusDialog(wxGetApp().mainframe, title, wxDEFAULT_DIALOG_STYLE)
{
    // The job posts the phase and percentage together on the UI thread.
    m_worker = std::make_unique<PlaterWorker<BoostThreadWorker>>(this, nullptr, "download_worker");
    m_help = new wxHyperlinkCtrl(this, wxID_ANY, _L("click here to see more info"),
                                 "https://wiki.bambulab.com/en/software/bambu-studio/failed-to-get-network-plugin");
    m_help->SetBackgroundColour(DialogStyle::Surface());
    m_help->SetNormalColour(wxColour(wxGetApp().dark_mode() ? "#61DA91" : "#10833D"));
    m_help->Hide();
    m_body->Add(m_help, 0);

    Bind(EVT_UPGRADE_UPDATE_MESSAGE, [this](wxCommandEvent& event) {
        if (!m_finished)
            SetDownloadStatus(wxEmptyString, wxString::Format("%s   %d%%", event.GetString(),
                              std::clamp(event.GetInt(), 0, 100)), event.GetInt());
    });
    Bind(EVT_UPGRADE_NETWORK_SUCCESS, [this](wxCommandEvent&) {
        m_finished = true;
        m_cancel->SetLabel(_L("Close"));
        SetDownloadStatus(wxEmptyString, _L("Install successfully."), 100);
        on_finish();
    });
    Bind(EVT_DOWNLOAD_NETWORK_FAILED, [this](wxCommandEvent&) {
        show_failure(_L("Failed to download the plug-in. Please check your firewall settings and vpn software, check and retry."));
    });
    Bind(EVT_INSTALL_NETWORK_FAILED, [this](wxCommandEvent&) {
        show_failure(_L("Failed to install the plug-in. Please check whether it is blocked or deleted by anti-virus software."));
    });
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_finished)
            Close();
        else
            m_worker->cancel_all();
    }, wxID_CANCEL);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        m_worker->cancel_all();
        event.Skip();
    });
}

DownloadProgressDialog::~DownloadProgressDialog() = default;

void DownloadProgressDialog::show_failure(const wxString& message)
{
    m_finished = true;
    m_cancel->SetLabel(_L("Close"));
    m_bar->Hide();
    m_help->Show();
    SetDownloadStatus(wxEmptyString, message, 0);
}

bool DownloadProgressDialog::Show(bool show)
{
    if (show && !IsShown()) {
        m_finished = false;
        m_bar->Show();
        m_help->Hide();
        m_cancel->SetLabel(_L("Cancel"));
        SetDownloadStatus(wxEmptyString, _L("Preparing to download..."), 0);
        CentreOnParent();
        auto job = make_job();
        job->set_event_handle(this);
        replace_job(*m_worker, std::move(job));
    }
    return DownloadStatusDialog::Show(show);
}

std::unique_ptr<UpgradeNetworkJob> DownloadProgressDialog::make_job()
{
    return std::make_unique<UpgradeNetworkJob>();
}

void DownloadProgressDialog::on_finish() { wxGetApp().restart_networking(); }

} // namespace Slic3r::GUI
