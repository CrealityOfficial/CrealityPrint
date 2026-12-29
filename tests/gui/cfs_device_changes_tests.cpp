#include "slic3r/GUI/print_manage/data/CfsDeviceChanges.hpp"
#include <cstdlib>
#include <iostream>

using nlohmann::json;

static void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

static json snapshot(json printers)
{
    return {{"data", {{"printerList", json::array({{{"list", printers}}})}}}};
}

int main()
{
    const json lan = {
        {"deviceType", 0}, {"mac", "AA"}, {"address", "192.168.1.2"},
        {"name", "Printer"}, {"online", true},
        {"boxsInfo", {{"materialBoxs", json::array({{{"id", 1}, {"materials", json::array()}}})}}}
    };
    const json cloud = {
        {"deviceType", 1}, {"mac", "SN1"}, {"address", "SN1"},
        {"name", "Cloud printer"}, {"tbId", "tb1"}, {"online", true}
    };
    const auto original = DM::cfs_device_snapshot(snapshot(json::array({lan, cloud})));
    auto changed = [&](const json& printer) {
        return DM::cfs_device_snapshot(snapshot(json::array({printer, cloud})));
    };
    require(original.devices == DM::cfs_device_snapshot(snapshot(json::array({cloud, lan}))).devices,
            "Reordering must not notify");
    for (const char* key : {"temperature", "printProgress", "currentLayer", "state"}) {
        auto printer = lan;
        printer[key] = 42;
        require(changed(printer).devices == original.devices, "Telemetry must not notify");
    }
    for (const char* key : {"name", "address", "model"}) {
        auto printer = lan;
        printer[key] = "changed";
        require(changed(printer).devices != original.devices, "Metadata must notify");
        require(changed(printer).cloud_devices == original.cloud_devices,
                "LAN changes must not request the cloud list");
    }
    auto printer = lan;
    printer["online"] = false;
    require(changed(printer).devices != original.devices, "Online state must notify");
    printer = lan;
    printer["deviceSn"] = "SN1";
    require(changed(printer).devices != original.devices, "Device serial changes must notify");
    printer = lan;
    printer["temperature"]["nozzle"] = {{"size", 0.6}, {"value", 200}};
    const auto nozzle_snapshot = changed(printer);
    require(nozzle_snapshot.devices != original.devices, "Nozzle diameter changes must notify");
    printer["temperature"]["nozzle"]["value"] = 210;
    require(changed(printer).devices == nozzle_snapshot.devices, "Nozzle temperature changes must not notify");
    printer = lan;
    printer["boxsInfo"]["materialBoxs"][0]["materials"].push_back({{"id", 0}, {"name", "PLA"}});
    require(changed(printer).devices != original.devices, "CFS slot changes must notify");
    require(changed(printer).cloud_devices == original.cloud_devices,
            "Box changes must not request the cloud list");
    require(DM::cfs_device_snapshot(snapshot(json::array({lan}))).devices != original.devices,
            "Removal must notify");
    require(DM::cfs_device_snapshot(snapshot(json::array({lan}))).cloud_devices != original.cloud_devices,
            "Cloud removal must refresh the cloud list");
    auto renamed_cloud = cloud;
    renamed_cloud["name"] = "Renamed cloud printer";
    require(DM::cfs_device_snapshot(snapshot(json::array({lan, renamed_cloud}))).cloud_devices != original.cloud_devices,
            "Cloud metadata must refresh the cloud list");
    require(DM::cfs_device_snapshot(json()).devices.empty(), "Empty startup cache is valid");
    std::cout << "CFS device change checks passed\n";
}
