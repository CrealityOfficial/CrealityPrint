#pragma once

#include "PrintConfig.hpp"

namespace Slic3r::PrintHostConfig {

// Printer presets may omit connection settings. Reading them must not modify the preset.
inline std::string webui(const ConfigOptionResolver& cfg)
{
    const auto* web = cfg.option<ConfigOptionString>("print_host_webui");
    return web ? web->value : std::string{};
}

inline std::string url(const ConfigOptionResolver& cfg)
{
    auto address = webui(cfg);
    if (address.empty()) {
        if (const auto* host = cfg.option<ConfigOptionString>("print_host"))
            address = host->value;
    }
    return address;
}

inline std::string api_key(const ConfigOptionResolver& cfg)
{
    const auto* type = cfg.option("host_type");
    if (!type || type->type() != coEnum || type->getInt() == htSimplyPrint)
        return {};
    const auto* key = cfg.option<ConfigOptionString>("printhost_apikey");
    return key ? key->value : std::string{};
}

} // namespace Slic3r::PrintHostConfig
