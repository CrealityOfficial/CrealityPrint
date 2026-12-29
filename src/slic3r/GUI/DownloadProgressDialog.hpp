#pragma once

#include "Widgets/DownloadStatusDialog.hpp"
#include "Jobs/Worker.hpp"
#include "Jobs/UpgradeNetworkJob.hpp"

class wxHyperlinkCtrl;

namespace Slic3r::GUI {

class DownloadProgressDialog : public DownloadStatusDialog
{
public:
    explicit DownloadProgressDialog(const wxString& title);
    ~DownloadProgressDialog() override;

protected:
    bool Show(bool show) override;
    virtual std::unique_ptr<UpgradeNetworkJob> make_job();
    virtual void on_finish();

private:
    void show_failure(const wxString& message);

    std::unique_ptr<Worker> m_worker;
    wxHyperlinkCtrl* m_help;
    bool m_finished = false;
};

} // namespace Slic3r::GUI
