#pragma once

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/NozzleProfileMigration.hpp"
#include <nlohmann/json.hpp>
#include <memory>
#include <set>
#include <stdexcept>

namespace Slic3r::GUI {
// Match ConfigOption's native JSON representation; never coerce scalar/vector
// shapes or silently substitute enum values while installing a new-format pack.
inline void validate_native_profile(nlohmann::json profile)
{
    normalize_nozzle_type_keys(profile);
    static const std::set<std::string> metadata {
        "type", "name", "from", "instantiation", "inherits", "setting_id",
        "filament_id", "alias", "version", "description"
    };
    for (auto field = profile.begin(); field != profile.end(); ++field) {
        const auto fail = [&] {
            throw std::runtime_error("Invalid native parameter " + field.key() + " in " +
                                     profile.value("name", std::string()));
        };
        if (metadata.count(field.key())) {
            if (!field->is_string()) fail();
            continue;
        }
        const ConfigOptionDef* def = print_config_def.get(field.key());
        if (!def) {
            throw std::runtime_error("Unsupported parameter " + field.key() + "; update the client");
        }
        std::unique_ptr<ConfigOption> option(def->create_default_option());
        if (def->is_scalar()) {
            if (!field->is_string()) fail();
            // JSON strings are already unescaped; deserializing coString would
            // interpret literal backslashes a second time (notably in G-code).
            if (def->type != coString && !option->deserialize(field->get<std::string>())) fail();
        } else {
            if (!field->is_array()) fail();
            std::string serialized;
            bool first = true;
            for (const auto& value : *field) {
                if (!value.is_string()) fail();
                if (!first) serialized += ',';
                serialized += value.get<std::string>();
                first = false;
            }
            if (def->type != coStrings && !option->deserialize(serialized)) fail();
        }
    }
}
} // namespace Slic3r::GUI
