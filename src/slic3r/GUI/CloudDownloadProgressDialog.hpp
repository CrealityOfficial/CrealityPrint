#ifndef slic3r_CloudDownloadProgressDialog_hpp_
#define slic3r_CloudDownloadProgressDialog_hpp_

#include "Widgets/DownloadStatusDialog.hpp"
#include <wx/timer.h>
#include <functional>
#include <string>

namespace Slic3r { namespace GUI {

class CloudDownloadProgressDialog : public DownloadStatusDialog
{
public:
    CloudDownloadProgressDialog(wxString title,
                                const std::string &user_id,
                                const std::string &file_id,
                                const wxString& project_name);
    struct Progress {
        int percent {0};
        bool completed {false};
        bool failed {false};
        bool cancelled {false};
        wxString filename;
        wxString text;
    };
    CloudDownloadProgressDialog(wxString title, std::function<Progress()> progress, std::function<void()> cancel);
    ~CloudDownloadProgressDialog();

    bool Show(bool show) override;
    int ShowModal() override;

private:
    void initialize_progress();
    void display_progress(int percent, const wxString& phase);
    void cancel_download();
    void on_close(wxCloseEvent &event);
    void on_timer(wxTimerEvent &event);

private:
    std::string m_user_id;
    std::string m_file_id;
    wxString m_target;
    int m_percent = 0;
    wxTimer m_timer;
    bool m_finished { false };
    bool m_cancel_pending { false };
    std::function<Progress()> m_progress;
    std::function<void()> m_cancel_callback;
};

}}

#endif