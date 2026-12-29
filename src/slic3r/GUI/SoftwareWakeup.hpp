#ifndef slic3r_GUI_SoftwareWakeup_hpp_
#define slic3r_GUI_SoftwareWakeup_hpp_

#include <string>
#include <vector>
#include <wx/uri.h>

namespace Slic3r { namespace GUI {

enum class WakeupSource { Ignore, Direct, Printables, CrealityCloud, Other, Unknown };

inline const char* wakeup_entry(WakeupSource source)
{
    switch (source) {
    case WakeupSource::Printables:    return "printables";
    case WakeupSource::CrealityCloud: return "creality_cloud";
    case WakeupSource::Direct:        return "direct";
    case WakeupSource::Other:         return "other";
    case WakeupSource::Unknown:       return "unknown";
    case WakeupSource::Ignore:        return nullptr;
    }
    return nullptr;
}

// Creality Cloud may return a signed OSS URL instead of its CDN URL. Match
// the model bucket and regional endpoint, never a filename or query parameter.
inline bool is_creality_cloud_oss_host(const wxString& host)
{
    const wxString bucket = host.BeforeFirst('.');
    const wxString endpoint = host.AfterFirst('.');
    return (bucket.StartsWith("internal-creality-") || bucket.StartsWith("file-creality-")) &&
           endpoint.StartsWith("oss-") && endpoint.AfterFirst('.') == "aliyuncs.com";
}

// The outer protocol identifies the application. Only the nested download
// host identifies the model source. Never retain a signed URL or a login code.
inline WakeupSource wakeup_link_source(const std::string& link)
{
    wxURI action;
    wxString file;
    if (!action.Create(wxString::FromUTF8(link)) || !action.HasScheme() ||
        action.HasUserInfo() || action.HasPort() || action.GetServer().CmpNoCase("open") != 0 ||
        (!action.GetPath().empty() && action.GetPath() != "/") ||
        !action.GetQuery().StartsWith("file=", &file) || file.empty())
        return WakeupSource::Ignore;

    const wxString scheme = action.GetScheme().Lower();
    if (scheme != "crealityprintlink" && scheme != "crealityprint" && scheme != "orcaslicer" &&
        scheme != "prusaslicer" && scheme != "bambustudio" && scheme != "cura")
        return WakeupSource::Ignore;

    wxURI download;
    if (!download.Create(wxURI::Unescape(file)) || !download.HasServer() ||
        download.GetServer().empty() || download.HasUserInfo() ||
        (download.GetScheme().CmpNoCase("https") != 0 && download.GetScheme().CmpNoCase("http") != 0))
        return WakeupSource::Ignore;

    const wxString host = download.GetServer().Lower();
    if (host == "printables.com" || host.EndsWith(".printables.com"))
        return WakeupSource::Printables;
    if (host == "crealitycloud.com" || host.EndsWith(".crealitycloud.com") ||
        host == "crealitycloud.cn" || host.EndsWith(".crealitycloud.cn") ||
        host == "file-cdn.creality.com" || host == "file-cdn-dev.creality.com" ||
        is_creality_cloud_oss_host(host))
        return WakeupSource::CrealityCloud;
    return WakeupSource::Other;
}

// One invocation can contain several files. Never emit a separate PV per file.
inline WakeupSource wakeup_source(const std::vector<std::string>& inputs)
{
    if (inputs.empty())
        return WakeupSource::Direct;

    WakeupSource source = WakeupSource::Ignore;
    for (const auto& input : inputs) {
        if (input.empty())
            continue;
        const auto current = input.find("://") == std::string::npos
            ? WakeupSource::Other : wakeup_link_source(input);
        if (current == WakeupSource::Ignore)
            continue;
        if (source != WakeupSource::Ignore && source != current)
            return WakeupSource::Unknown;
        source = current;
    }
    return source;
}

}} // namespace Slic3r::GUI

#endif
