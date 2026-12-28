#include "DataCenter.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
namespace DM{

struct DataCenter::priv
{
    nlohmann::json m_data;

    nlohmann::json m_current_device;
    DM::Device m_current_device_data;

    bool m_current_device_changed_state=false;
};

DataCenter::DataCenter():p(new priv)
{
}

void DataCenter::update_data(const nlohmann::json& datas)
{
    p->m_data = datas;

    DM::Device current_device_last = DM::Device::deserialize(p->m_current_device);
    const auto has_mappable_material = [](const DM::Device& device) {
        for (const auto& box : device.materialBoxes) {
            if (box.box_type == 0 || box.box_type == 2) {
                for (const auto& material : box.materials) {
                    if (!material.color.empty())
                        return true;
                }
            }
        }
        return false;
    };
    unsigned long last_box_info_hash = -1, cur_box_info_hash = -1;
    get_device_box_info_hash(p->m_current_device, last_box_info_hash);

    p->m_current_device = this->_get_acive_device(); 

    // When the device box info is first changed, it is also regarded as a device change
    get_device_box_info_hash(p->m_current_device, cur_box_info_hash); 
    bool box_info_hash_changed = cur_box_info_hash != -1 && last_box_info_hash == -1;  

    p->m_current_device_data = DM::Device::deserialize(p->m_current_device);
    set_cur_active_address(p->m_current_device_data.address);

    // The device list can fill in multi-color capability and material boxes after
    // the initial selection, without changing the device address.
    p->m_current_device_changed_state = box_info_hash_changed ||
        p->m_current_device_data.valid != current_device_last.valid ||
        p->m_current_device_data.mac != current_device_last.mac ||
        p->m_current_device_data.address != current_device_last.address ||
        p->m_current_device_data.model != current_device_last.model ||
        p->m_current_device_data.isMultiColorDevice != current_device_last.isMultiColorDevice ||
        has_mappable_material(p->m_current_device_data) != has_mappable_material(current_device_last);
}

// return empty string or hashBoxsInfo
bool DataCenter::get_device_box_info_hash(nlohmann::json& device_json, unsigned long& hash)
{ 
    bool ret = false;
    if (device_json.contains("boxsInfo") && device_json["boxsInfo"].contains("hashBoxsInfo")) {
        hash = device_json["boxsInfo"]["hashBoxsInfo"].get<int>();
        ret  = true;
    }
    return ret;
}

void DataCenter::set_cur_active_address(std::string& address)
{ 
    if (p->m_data.contains("data"))
        p->m_data["data"]["currentActivePrinterAddress"] = address; 
}

bool DataCenter::is_current_device_changed()
{
    return p->m_current_device_changed_state;
}

const nlohmann::json DataCenter::GetData()
{
    return p->m_data;
}

const nlohmann::json& DataCenter::get_data()
{ 
    return p->m_data; 
}

nlohmann::json DataCenter::find_printer_by_mac(const std::string& device_mac)
{
    try {

        nlohmann::json printerData;
        if(p->m_data.contains("data") && p->m_data["data"].contains("printerList"))
        {
            printerData = p->m_data["data"];
        }
        else
        {
            return nullptr;
        }

        if (!printerData.contains("printerList")) {
            return nullptr;
        }

        nlohmann::json foundPrinter = nullptr;

        for (const auto& group : printerData["printerList"]) 
        {
            if (!group.contains("list"))
            {
                continue;
            }

            for (const auto& printer : group["list"]) 
            {
                if(!printer.contains("mac") || !printer.contains("deviceType"))
                {
                    continue;
                }

                if (printer["mac"] == device_mac) {
                    if (printer["deviceType"] == 0 && printer["online"].get<bool>()) {
                        return printer; // 优先返回 deviceType 为 0 的打印机
                    } else if (printer["deviceType"] == 1) {
                        foundPrinter = printer; // 记录 deviceType 为 1 的打印机
                    }
                }
            }
        }

        return foundPrinter; // 如果没有找到 deviceType 为 0 的打印机，返回 deviceType 为 1 的打印机
    } 
    catch (std::exception& e) 
    {
        return nullptr;
    }

}

nlohmann::json DataCenter::get_current_device()
{
    return p->m_current_device;
}

const DM::Device&DataCenter::get_current_device_data()
{
    return p->m_current_device_data;
}

bool DataCenter::set_current_device(const std::string& device_mac, const nlohmann::json& fallback_device)
{
    DM::Device current_device_last = p->m_current_device_data;
    unsigned long last_box_info_hash = -1, cur_box_info_hash = -1;
    get_device_box_info_hash(p->m_current_device, last_box_info_hash);

    if (p->m_data.contains("data")) {
        p->m_data["data"]["currentActivePrinterMac"] = device_mac;
    }

    nlohmann::json next_device = find_printer_by_mac(device_mac);
    if ((next_device.is_null() || next_device.empty()) && fallback_device.is_object() && !fallback_device.empty()) {
        next_device = fallback_device;
    }

    if (next_device.is_null() || next_device.empty()) {
        p->m_current_device = nullptr;
        p->m_current_device_data = DM::Device();
        p->m_current_device_changed_state = current_device_last.valid;
        if (p->m_data.contains("data")) {
            p->m_data["data"]["currentActivePrinterAddress"] = "";
        }
        return false;
    }

    if (!device_mac.empty()) {
        next_device["mac"] = device_mac;
    }
    next_device["isCurrentDevice"] = true;

    p->m_current_device = next_device;

    get_device_box_info_hash(p->m_current_device, cur_box_info_hash);
    bool box_info_hash_changed = cur_box_info_hash != -1 && last_box_info_hash == -1;

    p->m_current_device_data = DM::Device::deserialize(p->m_current_device);
    p->m_current_device_data.isCurrentDevice = true;
    set_cur_active_address(p->m_current_device_data.address);

    p->m_current_device_changed_state = box_info_hash_changed ||
        p->m_current_device_data.address != current_device_last.address ||
        p->m_current_device_data.mac != current_device_last.mac;

    return p->m_current_device_data.valid;
}

DM::Device DataCenter::get_printer_data(std::string address)
{
    DM::Device data;
    try {

        nlohmann::json printerData;
        if (p->m_data.contains("data") && p->m_data["data"].contains("printerList"))
        {
            printerData = p->m_data["data"];
        }
        else
        {
            return data;
        }

        if (!printerData.contains("printerList")) {
            return data;
        }

        for (const auto& group : printerData["printerList"])
        {
            if (!group.contains("list"))
            {
                continue;
            }

            for (const auto& printer : group["list"])
            {
                if (!printer.contains("address"))
                {
                    continue;
                }

                if (printer["address"] == address) {
                    nlohmann::json printer_tmp = nlohmann::json(printer);

                     return DM::Device::deserialize(printer_tmp);
                }
            }
        }
    }
    catch (std::exception& e)
    {
        return data;
    }

    return data;
}

static const nlohmann::json* report_field(const nlohmann::json& owner, const char* name)
{
    const auto field = owner.find(name);
    return field == owner.end() ? nullptr : &*field;
}

static bool online_device_report(const nlohmann::json& device)
{
    const auto *online = report_field(device, "online");
    return online != nullptr && online->is_boolean() && online->get<bool>();
}

static std::optional<int> report_id(const nlohmann::json& entry, const char* key)
{
    const auto *id = report_field(entry, key);
    if (id == nullptr || !id->is_number_integer())
        return std::nullopt;
    if (id->is_number_unsigned()) {
        const auto value = id->get<unsigned long long>();
        if (value <= (std::numeric_limits<int>::max)())
            return int(value);
    } else {
        const auto value = id->get<long long>();
        if (value >= 0 && value <= (std::numeric_limits<int>::max)())
            return int(value);
    }
    return std::nullopt;
}

static const nlohmann::json* reported_material_boxes(const nlohmann::json& device)
{
    const auto *info = report_field(device, "boxsInfo");
    const auto *boxes = info != nullptr ? report_field(*info, "materialBoxs") : nullptr;
    return boxes != nullptr && boxes->is_array() ? boxes : nullptr;
}

static std::optional<bool> cfs_connection_from_report(const nlohmann::json& device)
{
    if (!online_device_report(device))
        return std::nullopt;

    // The raw device payload is forwarded under data. The top-level
    // cfsConnect and materialBoxs also have initialization defaults.
    const auto *data = report_field(device, "data");
    const auto *connected = data != nullptr ? report_field(*data, "cfsConnect") : nullptr;
    std::optional<bool> connection;
    if (connected != nullptr) {
        if (connected->is_boolean())
            connection = connected->get<bool>();
        else if (const auto value = report_id(*data, "cfsConnect"); value && (*value == 0 || *value == 1))
            connection = *value == 1;
    }
    if (connection.value_or(false))
        return true;

    const auto *boxes = reported_material_boxes(device);
    bool only_direct = boxes != nullptr;
    if (boxes != nullptr)
        for (const auto &box : *boxes) {
            const auto type = report_id(box, "type");
            if (type == 2) // The smart rack is reported separately from cfsConnect.
                return true;
            if (!connection.has_value() && type == 0)
                return true;
            only_direct = only_direct && type == 1;
        }
    if (connection.has_value())
        return connection;

    const auto *info = report_field(device, "boxsInfo");
    const auto *box_hash = info != nullptr ? report_field(*info, "hashBoxsInfo") : nullptr;
    return only_direct && box_hash != nullptr && box_hash->is_number_integer()
        ? std::optional<bool>(false) : std::nullopt;
}

static std::optional<K3NozzleFeed> nozzle_feed_from_report(
    const nlohmann::json& nozzle, const nlohmann::json* route, const std::map<int, int>& box_types)
{
    const auto *diameter = report_field(nozzle, "diameter");
    if (diameter == nullptr || !diameter->is_number())
        return std::nullopt;
    K3NozzleFeed feed;
    feed.diameter = diameter->get<double>();
    if (!std::isfinite(feed.diameter) || feed.diameter < 0.0)
        return std::nullopt;
    if (feed.diameter == 0.0)
        return feed; // The reported position has no installed nozzle.

    const auto flow = report_id(nozzle, "flow");
    const auto *sources = route != nullptr ? report_field(*route, "sources") : nullptr;
    if (!flow || *flow > 1 || sources == nullptr || !sources->is_array() || sources->empty())
        return std::nullopt;
    feed.flow = *flow;
    for (const auto &source : *sources) {
        const auto box = report_id(source, "boxId");
        const auto slot = report_id(source, "slotId");
        if (!box || !slot)
            return std::nullopt;
        const auto type = box_types.find(*box);
        if (type == box_types.end() || type->second < 0 || type->second > 2)
            return std::nullopt;
        if (type->second == 1)
            feed.direct_feed = true;
        else
            feed.cfs_slots.emplace_back(*box, *slot);
    }
    std::sort(feed.cfs_slots.begin(), feed.cfs_slots.end());
    feed.cfs_slots.erase(std::unique(feed.cfs_slots.begin(), feed.cfs_slots.end()), feed.cfs_slots.end());
    return feed;
}

static K3FeedReport k3_feed_from_report(const nlohmann::json& device)
{
    K3FeedReport report;
    report.online = online_device_report(device);
    report.has_cfs = cfs_connection_from_report(device);
    if (!report.has_cfs.value_or(false))
        return report;

    const auto *nozzle_list = report_field(device, "nozzleList");
    const auto *nozzles = nozzle_list != nullptr ? report_field(*nozzle_list, "nozzles") : nullptr;
    if (nozzles == nullptr || !nozzles->is_array())
        return report;

    std::map<int, int> box_types;
    if (const auto *boxes = reported_material_boxes(device))
        for (const auto &box : *boxes) {
            const auto id = report_id(box, "id");
            const auto type = report_id(box, "type");
            if (id && type) {
                const auto [entry, inserted] = box_types.emplace(*id, *type);
                if (!inserted && entry->second != *type)
                    entry->second = -1;
            }
        }

    std::map<int, const nlohmann::json*> routes_by_nozzle;
    if (const auto *routes = report_field(device, "nozzleFilament"); routes != nullptr && routes->is_array())
        for (const auto &route : *routes)
            if (const auto id = report_id(route, "id")) {
                const auto [entry, inserted] = routes_by_nozzle.emplace(*id, &route);
                if (!inserted)
                    entry->second = nullptr;
            }

    std::set<int> nozzle_ids;
    for (const auto &nozzle : *nozzles) {
        const auto id = report_id(nozzle, "id");
        if (!id || !nozzle_ids.insert(*id).second) {
            report.nozzles.clear();
            return report;
        }
        const auto route = routes_by_nozzle.find(*id);
        report.nozzles.push_back(nozzle_feed_from_report(
            nozzle, route != routes_by_nozzle.end() ? route->second : nullptr, box_types));
    }
    return report;
}

K3FeedReport resolve_k3_feed_report(K3FeedReport report, std::optional<bool> saved_cfs)
{
    if (!report.has_cfs.has_value()) {
        report.has_cfs = saved_cfs;
        if (!report.has_cfs.has_value() && !report.online)
            report.has_cfs = false; // Default for a new offline setup.
    }
    return report;
}

std::optional<bool> DataCenter::reported_cfs_connection(const std::string& device_mac)
{
    return device_mac.empty() ? std::nullopt : cfs_connection_from_report(find_printer_by_mac(device_mac));
}

K3FeedReport DataCenter::reported_k3_feed(const std::string& device_mac)
{
    return device_mac.empty() ? K3FeedReport{} : k3_feed_from_report(find_printer_by_mac(device_mac));
}

bool DataCenter::DeviceHasBoxColor(std::string address)
{
    DM::Device data = get_printer_data(address);
    if(data.valid){
        return data.boxColorInfos.size()>0;
    }

    return false;
}

// if current device is a cx Cloud device and a local device:
//      if the local device is online, return to the local device; otherwise, return to the cloud device
// If the current device is not both a cloud device and a local device:
//      just return directly
nlohmann::json DataCenter::_get_acive_device()
{
    nlohmann::json device_local(nullptr), device_cxy(nullptr), device_fluidd(nullptr);
    try
    {
        if (p->m_data.contains("data") && p->m_data["data"].contains("currentActivePrinterMac") && p->m_data["data"].contains("printerList"))
        {
            std::string mac = p->m_data["data"]["currentActivePrinterMac"].get<std::string>();
            for (const auto& group : p->m_data["data"]["printerList"])
            {
                if (!group.contains("list"))
                {
                    continue;
                }

                for (const auto& printer : group["list"])
                {
                    if (!printer.contains("mac") || !printer.contains("deviceType"))
                    {
                        continue;
                    }

                    if (printer["mac"] == mac) {
                        if (printer["deviceType"] == 0/* && printer["online"].get<bool>()*/) { // now support bundle offline device
                            // The same MAC may have multiple LAN entries (e.g. the same
                            // device added twice with different IPs, one online and one
                            // offline). Selection rule is kept consistent with the device
                            // list popup manager_duplicate_deivce:
                            //   1) prefer the online entry, so it is not overwritten by a
                            //      stale offline entry with the old IP;
                            //   2) if all are offline, keep the last one visited (after an
                            //      IP change the new entry comes later and is more accurate).
                            bool cur_local_online = !device_local.empty() && device_local.contains("online") && device_local["online"].get<bool>();
                            bool new_local_online = printer.contains("online") && printer["online"].get<bool>();
                            if (device_local.empty() || new_local_online || !cur_local_online) {
                                device_local = printer;
                            }
                        }
                        else if (printer["deviceType"] == 1) {
                            device_cxy = printer;
                        } else if (printer["deviceType"] == 1001) 
                        {
                            device_fluidd = printer;
                        }

                        // Only break early once an online LAN entry has been found;
                        // otherwise keep iterating so we don't miss an updated online
                        // entry under the same MAC.
                        bool local_online = !device_local.empty() && device_local.contains("online") && device_local["online"].get<bool>();
                        if (local_online && !device_cxy.empty())
                            break;
                    }
                }
            }
        }
    }
    catch (std::exception& e)
    {
        return nullptr;
    }

    if (!device_local.empty() && !device_cxy.empty())
    {
        return device_local["online"].get<bool>() ? device_local : device_cxy;
    }
    else
    {
        if (device_local.empty() && device_cxy.empty() && !device_fluidd.empty()) 
        {
            return device_fluidd;
        }

        if (device_local.empty()) 
        {
            return device_cxy;
        }

        return device_local;
    }
}

DataCenter& DataCenter::Ins()
{
    static DataCenter obj;
    return obj;
}
}