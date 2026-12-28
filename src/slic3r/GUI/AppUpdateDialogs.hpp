#ifndef slic3r_AppUpdateDialogs_hpp_
#define slic3r_AppUpdateDialogs_hpp_

#include "MsgDialog.hpp"
#include "Widgets/DownloadStatusDialog.hpp"
#include <cstddef>

namespace Slic3r {
namespace GUI {

class AppUpdateProgressDialog : public DownloadStatusDialog
{
public:
    AppUpdateProgressDialog(wxWindow* parent);
    ~AppUpdateProgressDialog() override;
    
    void prepare_download(const std::string& version);
    void update_progress(int percent, const wxString& msg);
    bool Show(bool show = true) override;
    void close_imgui_notification();

private:
    void cancel_download();

    wxString m_update_name;
    int m_last_percent;
    wxString m_last_msg;

    void show_imgui_notification();
    void restore_from_imgui_notification();
    static size_t imgui_notification_id();
};

class AppUpdateFinishDialog final : public MessageDialog
{
public:
    explicit AppUpdateFinishDialog(wxWindow* parent);
};

class AppUpdateErrorDialog final : public MsgDialog
{
public:
    explicit AppUpdateErrorDialog(wxWindow* parent);
    void SetErrorMsg(const wxString& msg);

private:
    wxStaticText* m_text;
};

}
}

#endif
