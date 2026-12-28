#ifndef slic3r_CloudFileDownloadDialog_hpp_
#define slic3r_CloudFileDownloadDialog_hpp_
#include "nlohmann/json.hpp"
class wxWebView;
namespace Slic3r { namespace GUI {
void handle_download_file_command(wxWebView* browser, const nlohmann::json& message);
}}
#endif
