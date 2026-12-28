#include "AppUpdateDialogs.hpp"
#include "GUI_App.hpp"
#include "AppUpdater.hpp"
#include "NotificationManager.hpp"
#include "Downloader.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "libslic3r/libslic3r.h"
#include <algorithm>
#include <wx/dcclient.h>
#include "Widgets/Label.hpp"
#include <wx/stattext.h>

namespace Slic3r {
namespace GUI {

namespace {
wxString normalize_progress_msg(wxString msg)
{
    msg.Trim(true).Trim(false);

    if (msg.EndsWith("%")) {
        int i = static_cast<int>(msg.length()) - 2;
        while (i >= 0 && wxIsdigit(static_cast<unsigned int>(msg[i])))
            --i;
        if (i < static_cast<int>(msg.length()) - 2) {
            int j = i;
            while (j >= 0 && wxIsspace(static_cast<unsigned int>(msg[j])))
                --j;
            msg = msg.Left(j + 1);
        }
    }

    msg.Trim(true).Trim(false);

    if (msg.EndsWith("..."))
        msg.RemoveLast(3);
    while (msg.EndsWith("."))
        msg.RemoveLast();

    msg.Trim(true).Trim(false);
    return msg;
}

} // namespace

AppUpdateProgressDialog::AppUpdateProgressDialog(wxWindow* parent)
    : DownloadStatusDialog(parent, _L("Downloading Update"), wxDEFAULT_DIALOG_STYLE | wxMINIMIZE_BOX)
    , m_update_name(SLIC3R_APP_FULL_NAME)
    , m_last_percent(0)
{
    SetDownloadStatus(m_update_name, _L("Preparing to download..."), 0);
    Bind(wxEVT_ICONIZE, [this](wxIconizeEvent& event) {
        if (event.IsIconized()) {
            show_imgui_notification();
            Hide();
        } else {
            event.Skip();
        }
    });
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { cancel_download(); }, wxID_CANCEL);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { cancel_download(); });
}

void AppUpdateProgressDialog::cancel_download()
{
    AppUpdater::getInstance().cancel_download();
    close_imgui_notification();
    if (IsModal())
        EndModal(wxID_CANCEL);
    else
        Hide();
}

AppUpdateProgressDialog::~AppUpdateProgressDialog()
{
    close_imgui_notification();
}

void AppUpdateProgressDialog::prepare_download(const std::string& version)
{
    m_update_name = wxString(SLIC3R_APP_FULL_NAME);
    if (!version.empty())
        m_update_name += " " + wxString::FromUTF8(version);
    update_progress(0, _L("Preparing to download..."));
}

void AppUpdateProgressDialog::update_progress(int percent, const wxString& msg)
{
    percent = std::min(100, percent);
    m_last_percent = percent;
    m_last_msg = msg;
    const wxString normalized = normalize_progress_msg(msg);
    wxString status;
    if (percent <= 0 && normalized == normalize_progress_msg(_L("Preparing to download..."))) {
        status = _L("Preparing to download...");
    } else {
        const wxString base = normalized.empty() ? wxString(_L("Downloading")) : normalized;
        status = percent < 0 ? base : wxString::Format(_L("%s (%d%% Completed)"), base, percent);
    }
    SetDownloadStatus(m_update_name, status, percent);

    if (IsShown() && !IsIconized()) {
        close_imgui_notification();
        return;
    }

    NotificationManager* nm = wxGetApp().notification_manager();
    if (nm) {
        float p = 0.f;
        if (percent <= 0) p = 0.f;
        else if (percent >= 100) p = 1.f;
        else p = static_cast<float>(percent) / 100.f;
        nm->set_download_URL_progress(imgui_notification_id(), p);
    }
}

bool AppUpdateProgressDialog::Show(bool show)
{
    if (show) {
        close_imgui_notification();
        RefreshDownloadTheme();
        // Ensure dialog is centered on screen when showing
        CentreOnParent();
        if (wxGetApp().plater() && wxGetApp().plater()->get_current_canvas3D())
            wxGetApp().plater()->get_current_canvas3D()->schedule_extra_frame(0);
    }
    return DPIDialog::Show(show);
}

void AppUpdateProgressDialog::close_imgui_notification()
{
    NotificationManager* nm = wxGetApp().notification_manager();
    if (nm)
        nm->close_download_URL_notification(imgui_notification_id());
}

void AppUpdateProgressDialog::show_imgui_notification()
{
    NotificationManager* nm = wxGetApp().notification_manager();
    if (!nm)
        return;

    // The minimized progress notification has room for one title line.
    const std::string name = m_update_name.ToUTF8().data();
    nm->push_download_URL_progress_notification(imgui_notification_id(), name,
        [this](DownloaderUserAction action, int) {
            if (action == DownloaderUserAction::DownloadUserCanceled) {
                wxCommandEvent evt(wxEVT_BUTTON, wxID_CANCEL);
                wxPostEvent(this, evt);
                return true;
            }
            if (action == DownloaderUserAction::DownloadUserOpenedFolder) {
                this->restore_from_imgui_notification();
                return true;
            }
            return true;
        });

    update_progress(m_last_percent, m_last_msg);

    if (wxGetApp().plater() && wxGetApp().plater()->get_current_canvas3D())
        wxGetApp().plater()->get_current_canvas3D()->schedule_extra_frame(0);
}

void AppUpdateProgressDialog::restore_from_imgui_notification()
{
    close_imgui_notification();
    Iconize(false);
    DPIDialog::Show(true);
    Raise();
}

size_t AppUpdateProgressDialog::imgui_notification_id()
{
    return 1000000000u;
}

AppUpdateFinishDialog::AppUpdateFinishDialog(wxWindow* parent)
    : MessageDialog(parent, _L("Update downloaded successfully. Install now?"), _L("Update Ready"),
                    wxYES | wxCANCEL | wxCANCEL_DEFAULT | wxICON_INFORMATION)
{
    SetButtonLabel(wxID_YES, _L("Install Now"));
    SetButtonLabel(wxID_CANCEL, _L("Install Later"));
    CentreOnParent();
}

AppUpdateErrorDialog::AppUpdateErrorDialog(wxWindow* parent)
    : MsgDialog(parent, _L("Update Failed"), wxEmptyString, wxICON_ERROR)
{
    m_text = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_text->SetForegroundColour(DialogStyle::Text());
    content_sizer->Add(m_text, 0, wxEXPAND);
    add_button(wxID_RETRY, true, _L("Retry"));
    add_button(wxID_CANCEL, false, _L("Close"));
    SetErrorMsg(_L("An error occurred during download."));
}

void AppUpdateErrorDialog::SetErrorMsg(const wxString& msg)
{
    wxClientDC dc(m_text);
    dc.SetFont(m_text->GetFont());
    wxString wrapped;
    const auto size = ::Label::split_lines(dc, FromDIP(420), msg, wrapped);
    m_text->SetLabelText(wrapped);
    m_text->SetMinSize(size + FromDIP(wxSize(4, 2)));
    finalize();
}

} // namespace GUI
} // namespace Slic3r
