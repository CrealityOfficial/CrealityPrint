#pragma once

#include <algorithm>
#include <sstream>
#include <string>
#include <utility>
#include <vector>
#include <nlohmann/json.hpp>

namespace Slic3r::GUI {

struct PrinterCreationCategory
{
    std::string label;
    std::vector<std::string> models;
    bool full_names = false;

    void add(const std::string &model)
    {
        if (!model.empty() && std::find(models.begin(), models.end(), model) == models.end())
            models.push_back(model);
    }

    std::string model_name(int index) const
    {
        if (index < 0 || size_t(index) >= models.size())
            return {};
        const auto &name = models[index];
        return full_names || name.find(label + " ") == 0 ? name : label + " " + name;
    }
};

// The loader supplies localized series names and alternating display/internal names
// for each nozzle. Only the full display name belongs in printer_model.
template<class VendorMap>
std::vector<PrinterCreationCategory> printer_creation_catalog(const nlohmann::json &catalog, const VendorMap &vendors)
{
    std::vector<PrinterCreationCategory> result;
    const auto machine = catalog.find("machine");
    if (machine != catalog.end() && machine->is_array()) {
        for (const auto &series : *machine) {
            const auto name = series.find("name");
            const auto printers = series.find("printers");
            if (name == series.end() || !name->is_string() || printers == series.end() || !printers->is_string())
                continue;
            std::string label = name->get<std::string>();
            // Non-Creality brands are encoded as "brand|series".
            const auto separator = label.find('|');
            if (separator != std::string::npos)
                label.erase(0, separator + 1);
            if (label.empty())
                continue;
            if (separator == std::string::npos)
                label = "Creality " + label;
            PrinterCreationCategory category{label, {}, true};
            std::istringstream pairs(printers->get<std::string>());
            std::string model, internal;
            while (std::getline(pairs, model, ';') && std::getline(pairs, internal, ';')) {
                if (model != "Creality ")
                    category.add(model);
            }
            if (!category.models.empty())
                result.push_back(std::move(category));
        }
    }

    // Keep the legacy choices when the regional catalogue is unavailable.
    if (result.empty()) {
        result.push_back({"Creality ENDER", {"Ender-3", "Ender-3 BLTouch", "Ender-3 Pro", "Ender-3 Neo", "Ender-3 V2 Neo",
                                            "Ender-3 S1 Plus", "Ender-3 Max", "Ender-3 Max Neo", "Ender-4", "Ender-5 Pro",
                                            "Ender-7", "Ender-2", "Ender-2 Pro"}});
        result.push_back({"Creality CR", {"CR-5 Pro", "CR-5 Pro H", "CR-10 SMART", "CR-10 SMART Pro", "CR-10 Mini",
                                         "CR-10", "CR-10 v3", "CR-10 S", "CR-10 v2", "CR-10 S Pro", "CR-10 S Pro v2",
                                         "CR-10 S4", "CR-10 S5", "CR-20", "CR-20 Pro", "CR-200B", "CR-8"}});
        result.push_back({"Creality SERMOON", {"Sermoon-D1", "Sermoon-V1", "Sermoon-V1 Pro"}});
    }

    // Retain existing third-party choices. Resolve previously empty groups from
    // the same installed vendor profiles used for reference templates.
    static const std::vector<PrinterCreationCategory> other_vendors = {
        {"Anker", {"Anker M5", "Anker M5 All-Metal Hot End", "Anker M5C"}},
        {"Anycubic", {"Kossel Linear Plus", "Kossel Pulley(Linear)", "Mega Zero", "i3 Mega", "Predator"}},
        {"Artillery", {"sidewinder X1", "Genius", "Hornet"}},
        {"Bambulab", {}},
        {"BIQU", {"BX"}},
        {"Comgrow", {}},
        {"Custom Printer", {}},
        {"Elegoo", {}},
        {"Flashforge", {}},
        {"FLSun", {"FLSun QQs Pro", "FLSun Q5"}},
        {"FlyingBear", {}},
        {"Folgertech", {}},
        {"InfiMech", {}},
        {"Kingroon", {}},
        {"Peopoly", {}},
        {"Prusa", {}},
        {"Qidi", {}},
        {"Raise3D", {}},
        {"RatRig", {"V-core-3 300mm", "V-Core-3 400mm", "V-Core-3 500mm", "V-Minion"}},
        {"SecKit", {}},
        {"Snapmaker", {"A250", "A350"}},
        {"Sovol", {"SV06", "SV06 PLUS", "SV05", "SV04", "SV03 / SV03 BLTOUCH",
                      "SVO2 / SV02 BLTOUCH", "SVO1 / SV01 BLToUCH", "SV01 PRO"}},
        {"Tronxy", {}},
        {"TwoTrees", {}},
        {"UltiMaker", {}},
        {"Vivedino", {}},
        {"Voron", {"v2 250mm3", "v2 300mm3", "v2 350mm3", "v1 250mm3", "v1 300mm3",
                      "v1 350mm3", "Zero 120mm3", "Switchwire"}},
        {"Voxelab", {}},
        {"Vzbot", {}},
        {"Wanhao", {}},
        {"Morandi", {}},
    };
    for (auto category : other_vendors) {
        if (category.models.empty()) {
            for (const auto &entry : vendors) {
                if (entry.second.name != category.label)
                    continue;
                for (const auto &model : entry.second.models)
                    category.add(model.name);
                category.full_names = true;
                break;
            }
        }
        if (!category.models.empty())
            result.push_back(std::move(category));
    }
    return result;
}

} // namespace Slic3r::GUI
