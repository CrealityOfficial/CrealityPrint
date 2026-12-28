#ifndef DM_CfsDeviceChanges_hpp_
#define DM_CfsDeviceChanges_hpp_

#include "nlohmann/json.hpp"

namespace DM {

struct CfsDeviceSnapshot
{
    nlohmann::json devices = nlohmann::json::object();
    nlohmann::json cloud_devices = nlohmann::json::object();
};

// Ignore grouping/order and telemetry such as temperatures and print progress.
inline CfsDeviceSnapshot cfs_device_snapshot(const nlohmann::json& envelope)
{
    CfsDeviceSnapshot result;
    const auto data = envelope.find("data");
    if (data == envelope.end() || !data->is_object())
        return result;
    const auto groups = data->find("printerList");
    if (groups == data->end() || !groups->is_array())
        return result;

    for (const auto& group : *groups) {
        const auto list = group.find("list");
        if (list == group.end() || !list->is_array())
            continue;
        for (const auto& printer : *list) {
            const auto type = printer.find("deviceType");
            if (type == printer.end() || (*type != 0 && *type != 1))
                continue;
            nlohmann::json fields = nlohmann::json::object();
            for (const char* key : {"deviceType", "mac", "address", "name", "model", "oldPrinter",
                                    "tbId", "online", "localOnline", "cloudOnline", "deviceSn",
                                    "printerIntName", "nozzleList", "nozzleFilament"}) {
                const auto value = printer.find(key);
                if (value != printer.end())
                    fields[key] = *value;
            }
            const auto temperature = printer.find("temperature");
            if (temperature != printer.end() && temperature->is_object()) {
                const auto nozzle = temperature->find("nozzle");
                if (nozzle != temperature->end() && nozzle->is_object() && nozzle->contains("size"))
                    fields["nozzleSize"] = (*nozzle)["size"];
            }
            const auto identity = nlohmann::json::array({
                *type, printer.value("mac", nlohmann::json()),
                printer.value("address", nlohmann::json())
            }).dump();
            // Box-only changes do not require cloud device-list HTTP requests.
            if (*type == 1)
                result.cloud_devices[identity] = fields;
            const auto boxes = printer.find("boxsInfo");
            if (boxes != printer.end())
                fields["boxsInfo"] = *boxes;
            result.devices[identity] = std::move(fields);
        }
    }
    return result;
}

} // namespace DM
#endif
