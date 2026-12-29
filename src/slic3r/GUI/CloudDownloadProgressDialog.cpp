#include "CloudDownloadProgressDialog.hpp"
#include "MainFrame.hpp"
#include "Widgets/Button.hpp"
#include <algorithm>

#include "GUI_App.hpp"
#include "I18N.hpp"

namespace Slic3r { namespace GUI {

CloudDownloadProgressDialog::CloudDownloadProgressDialog(wxString title,
                                                         const std::string &user_id,
                                                         const std::string &file_id,
                                                         const wxString& project_name)
    : DownloadStatusDialog(static_cast<wxWindow*>(wxGetApp().mainframe), title, wxDEFAULT_DIALOG_STYLE)
    , m_user_id(user_id)
    , m_file_id(file_id)
    , m_target(project_name)
    , m_timer(this)
{
    Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { cancel_download(); }, wxID_CANCEL);
    Bind(wxEVT_CLOSE_WINDOW, &CloudDownloadProgressDialog::on_close, this);
    Bind(wxEVT_TIMER, &CloudDownloadProgressDialog::on_timer, this);
}

CloudDownloadProgressDialog::CloudDownloadProgressDialog(wxString title, std::function<Progress()> progress,
                                                         std::function<void()> cancel)
    : CloudDownloadProgressDialog(title, {}, {}, wxEmptyString)
{
    m_progress = std::move(progress);
    m_cancel_callback = std::move(cancel);
}

CloudDownloadProgressDialog::~CloudDownloadProgressDialog() { m_timer.Stop(); }

void CloudDownloadProgressDialog::display_progress(int percent, const wxString& phase)
{
    m_percent = std::clamp(percent, 0, 100);
    const wxString status = phase.empty() ? wxString(_L("Downloading...")) : phase;
    SetDownloadStatus(m_target, wxString::Format("%s   %d%%", status, m_percent), m_percent);
}

void CloudDownloadProgressDialog::initialize_progress()
{
    if (m_timer.IsRunning())
        return;
    m_finished = false;
    m_cancel_pending = false;
    m_cancel->Enable();
    if (m_progress) {
        const auto progress = m_progress();
        m_target = progress.filename;
        display_progress(progress.percent, progress.text);
    } else {
        display_progress(0, _L("Downloading..."));
    }
    CentreOnParent();
    m_timer.Start(200);
}

void CloudDownloadProgressDialog::cancel_download()
{
    if (m_progress) {
        if (!m_cancel_pending) {
            m_cancel_pending = true;
            SetDownloadStatus(m_target, _L("Cancelling..."), m_percent);
            m_cancel->Disable();
            if (m_cancel_callback) m_cancel_callback();
        }
        return; // Keep the UI responsive until the worker acknowledges cancellation.
    }
    m_timer.Stop();
    wxGetApp().cancel_3mf_download(m_user_id, m_file_id);
    if (IsModal()) EndModal(wxID_CANCEL);
    else Close();
}

bool CloudDownloadProgressDialog::Show(bool show)
{
    if (show) initialize_progress();
    else m_timer.Stop();
    return DPIDialog::Show(show);
}

int CloudDownloadProgressDialog::ShowModal()
{
    initialize_progress();
    return DPIDialog::ShowModal();
}

void CloudDownloadProgressDialog::on_timer(wxTimerEvent &)
{
    if (m_finished) return;
    if (m_progress) {
        const auto progress = m_progress();
        if (!m_cancel_pending) {
            m_target = progress.filename;
            display_progress(progress.percent, progress.text);
        }
        if (progress.completed || progress.failed || progress.cancelled) {
            m_finished = true;
            m_timer.Stop();
            const int result = m_cancel_pending || progress.cancelled ? wxID_CANCEL : progress.failed ? wxID_ABORT : wxID_OK;
            if (IsModal()) EndModal(result);
            else Close();
        }
        return;
    }
    int percent = wxGetApp().get_3mf_download_progress(m_user_id, m_file_id);
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    display_progress(percent, _L("Downloading..."));

    if (percent >= 100) {
        m_finished = true;
        m_timer.Stop();

        // Retrieve the downloaded file path before closing, so we can trigger
        // import after the dialog is fully gone.
        std::string file_path = wxGetApp().get_3mf_download_path(m_user_id, m_file_id);

        // Close the dialog first, then schedule the import via CallAfter so
        // the download progress dialog is fully destroyed before the import
        // progress dialog appears — preventing two dialogs from overlapping.
        if (IsModal()) EndModal(wxID_CLOSE);
        else Close();

        if (!file_path.empty()) {
            wxTheApp->CallAfter([file_path]() {
                wxGetApp().request_model_download(wxString::FromUTF8(file_path.c_str()));
            });
        }
    }
}

void CloudDownloadProgressDialog::on_close(wxCloseEvent &event)
{
    if (m_progress && !m_finished) {
        cancel_download();
        if (event.CanVeto()) event.Veto();
        return;
    }
    if (m_timer.IsRunning()) m_timer.Stop();
    // If shown modally, ensure we exit the modal loop first so the parent
    // window is re-enabled correctly. Avoid destroying a stack-allocated
    // dialog while still in the modal loop.
    if (IsModal()) {
        EndModal(wxID_CANCEL);
        // Do not call Destroy() here for modal dialog; the caller owns
        // the object (often on stack) and will be cleaned up after ShowModal returns.
    } else {
        Destroy();
    }
}

}} // namespace Slic3r::GUI