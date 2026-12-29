#ifndef DM_DataCenter_hpp_
#define DM_DataCenter_hpp_
#include "nlohmann/json.hpp"
#include "DataType.hpp"
#include <optional>
#include <utility>
#include <vector>

namespace DM{

// Keep K3 nozzle settings and slice grouping on direct feed while the printer assigns the actual spools.
inline constexpr bool k3_cfs_grouping_enabled = false;

struct K3NozzleFeed
{
    double diameter { 0.0 };
    int flow { 0 };
    bool direct_feed { false };
    std::vector<std::pair<int, int>> cfs_slots;

    bool operator==(const K3NozzleFeed& other) const
    {
        return diameter == other.diameter && flow == other.flow &&
            direct_feed == other.direct_feed && cfs_slots == other.cfs_slots;
    }
};

struct K3FeedReport
{
    bool online { false };
    std::optional<bool> has_cfs;
    // Physical order from nozzleList. A missing entry means unconfirmed.
    std::vector<std::optional<K3NozzleFeed>> nozzles;

    bool operator==(const K3FeedReport& other) const
    {
        return has_cfs == other.has_cfs && nozzles == other.nozzles;
    }
};

K3FeedReport resolve_k3_feed_report(K3FeedReport report, std::optional<bool> saved_cfs);

class DataCenter
{
public:
    DataCenter();
    void update_data(const nlohmann::json&datas);
    bool is_current_device_changed();
    const nlohmann::json GetData();
    const nlohmann::json& get_data();
    
    nlohmann::json find_printer_by_mac(const std::string& device_mac);
    std::optional<bool> reported_cfs_connection(const std::string& device_mac);
    K3FeedReport reported_k3_feed(const std::string& device_mac);
    nlohmann::json get_current_device();
    const DM::Device& get_current_device_data();
    bool set_current_device(const std::string& device_mac, const nlohmann::json& fallback_device = nlohmann::json());
    DM::Device get_printer_data(std::string address);
    bool DeviceHasBoxColor(std::string address);

private:
    nlohmann::json _get_acive_device();
    void set_cur_active_address(std::string& address);
    bool get_device_box_info_hash(nlohmann::json& device_json, unsigned long& hash);
    struct priv;
    std::unique_ptr<priv> p;
public:
    static DataCenter&Ins();
};
}
#endif /* RemotePrint_DeviceDB_hpp_ */
