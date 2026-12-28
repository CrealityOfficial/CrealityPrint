#pragma once

#include "slic3r/Utils/Http.hpp"
#include <atomic>

namespace RemotePrint::LanPrinterProxy {

inline constexpr char config_key[] = "bypass_lan_printer_proxy";
// Networking workers read this value without accessing the UI's AppConfig.
inline std::atomic_bool bypass{true};

inline const char* no_proxy_list()
{
    // nullptr lets libcurl use the process's proxy and NO_PROXY settings.
    return bypass.load() ? "*" : nullptr;
}

inline void apply(Slic3r::Http& request)
{
    if (const char* hosts = no_proxy_list())
        request.noproxy(hosts);
}

} // namespace RemotePrint::LanPrinterProxy
