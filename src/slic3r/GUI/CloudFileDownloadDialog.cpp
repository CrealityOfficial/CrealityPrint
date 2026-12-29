#include "CloudFileDownloadDialog.hpp"
#include "CloudFileDownload.hpp"
#include "CloudDownloadProgressDialog.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Plater.hpp"
#include "MsgDialog.hpp"
#include "I18N.hpp"
#include "Jobs/Worker.hpp"
#include "print_manage/AppUtils.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Utils.hpp"
#include <wx/weakref.h>

namespace Slic3r { namespace GUI {
namespace {
bool download_file_command_active = false; // Accessed only by the UI thread.
}

void handle_download_file_command(wxWebView* browser, const nlohmann::json& message)
{
    wxWeakRef<wxWebView> view(browser);
    auto reply = [view, command = message.value("command", std::string("stl_download_start")),
                  sequence = message.value("sequence_id", nlohmann::json(""))]
                 (const std::string& state, int code, const std::string& detail, const nlohmann::json& files = nlohmann::json::array()) {
        if (!view || view->IsBeingDeleted()) return;
        nlohmann::json response = {{"command", command}, {"sequence_id", sequence},
                                  {"state", state}, {"code", code}, {"message", detail}, {"files", files}};
        DM::AppUtils::PostMsg(view.get(), response);
    };
    if (download_file_command_active) { reply("failed", 1, "A file download is already in progress"); return; }
    CloudFileDownload::Request request;
    try {
        request = CloudFileDownload::parse_request(message);
    } catch (const std::exception& e) {
        reply("failed", 1, e.what());
        return;
    }
    download_file_command_active = true;
    // Leave the web message handler before opening the modal progress window.
    wxGetApp().CallAfter([request = std::move(request), reply]() {
        ScopeGuard clear_busy([] { download_file_command_active = false; });
        try {
            if (!wxGetApp().mainframe || !wxGetApp().plater()) { reply("failed", 1, "Editor is unavailable"); return; }
            CloudFileDownload::Task task(request, std::filesystem::u8path(wxGetApp().app_config->get("download_path")),
                                         wxGetApp().get_extra_header());
            int result = wxID_CANCEL;
            {
                CloudDownloadProgressDialog dialog(_L("Download"), [&task, &request] {
                    const auto progress = task.progress();
                    CloudDownloadProgressDialog::Progress status;
                    status.percent = progress.percent;
                    if (progress.file_index < request.files.size())
                        status.filename = wxString::FromUTF8(request.files[progress.file_index].filename);
                    status.completed = progress.state == CloudFileDownload::State::Completed;
                    status.failed = progress.state == CloudFileDownload::State::Failed;
                    status.cancelled = progress.state == CloudFileDownload::State::Cancelled;
                    status.text = wxString::Format("%s (%zu/%zu)", progress.decompressing ? _L("Unzipping...") : _L("Downloading..."),
                                                   progress.file_index + 1, request.files.size());
                    return status;
                }, [&task] { task.cancel(); });
                task.start();
                reply("downloading", 0, "Download started");
                result = dialog.ShowModal();
            } // Destroy the download dialog before model import opens its own progress UI.
            if (result != wxID_OK) task.cancel();
            task.wait();
            if (result == wxID_CANCEL) { reply("cancelled", 0, "Download cancelled"); return; }
            if (result != wxID_OK) {
                const auto detail = task.progress().error;
                reply("failed", 1, detail);
                MessageDialog dialog(wxGetApp().mainframe, _L("Download failed") + "\n" + from_u8(detail),
                                     _L("Warning"), wxOK | wxICON_WARNING);
                dialog.ShowModal();
                return;
            }
            std::vector<boost::filesystem::path> imports;
            nlohmann::json downloaded = nlohmann::json::array();
            for (size_t index = 0; index < task.paths().size(); ++index) {
                const auto& path = task.paths()[index];
                downloaded.push_back({{"fileId", request.files[index].id}, {"path", path.u8string()}});
                if (request.open_slice) downloaded.back()["filekey"] = request.files[index].id;
                if (request.files[index].is_importable()) imports.emplace_back(path.native());
            }
            if (!wxGetApp().mainframe || !wxGetApp().plater()) { reply("failed", 1, "Editor is unavailable", downloaded); return; }
            auto* plater = wxGetApp().plater();
            if (request.open_slice || !imports.empty()) {
                if (!plater->get_ui_job_worker().is_idle()) {
                    reply("failed", 1, "Files downloaded, but the editor is busy", downloaded);
                    return;
                }
                wxGetApp().clear_cloud_model_download();
                if (!request.model_id.empty()) wxGetApp().set_cloud_model_download(request.model_id);
            }
            if (request.open_slice) {
                const boost::filesystem::path slice(task.slice_path().native());
                reply("opening", 0, "Files downloaded; opening slice preview", downloaded);
                if (!plater->load_gcode(from_path(slice))) {
                    reply("failed", 1, "Slice preview was cancelled or could not be opened", downloaded);
                    return;
                }
                downloaded.front()["previewPath"] = task.slice_path().u8string();
                reply("completed", 0, "Slice opened in preview", downloaded);
            } else if (!imports.empty()) {
                wxGetApp().mainframe->select_tab(MainFrame::tp3DEditor);
                reply("importing", 0, "Files downloaded; starting Import workflow", downloaded);
                if (!plater->import_downloaded_models(imports)) {
                    reply("failed", 1, "Files downloaded, but import was cancelled or failed", downloaded);
                    return;
                }
                reply("imported", 0, "Files processed by Import workflow", downloaded);
            } else {
                reply("completed", 0, "Files downloaded", downloaded);
            }
        } catch (const std::exception& e) {
            reply("failed", 1, e.what());
        }
    });
}

}} // namespace Slic3r::GUI
