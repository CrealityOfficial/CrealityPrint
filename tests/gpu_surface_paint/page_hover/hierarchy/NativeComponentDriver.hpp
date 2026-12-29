#pragma once
#include "../Hooks.hpp"
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace Slic3r::GUI::PageHoverTest {
struct NativeComponentConfig {
    nlohmann::json request;
    std::filesystem::path shader_directory,output,artifact_directory;

    static NativeComponentConfig load(const std::filesystem::path& path,bool complete_groups=false,bool cpu_sparse=false) {
        if(complete_groups&&cpu_sparse)throw std::invalid_argument("native component modes are mutually exclusive");
        std::ifstream input(path,std::ios::binary);
        if(!input)throw std::invalid_argument("native component config missing");
        std::vector<std::set<std::string>> keys;
        const auto unique=[&](int,nlohmann::json::parse_event_t event,nlohmann::json& value) {
            if(event==nlohmann::json::parse_event_t::object_start)keys.emplace_back();
            if(event==nlohmann::json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                throw std::invalid_argument("duplicate native component config key");
            if(event==nlohmann::json::parse_event_t::object_end)keys.pop_back();
            return true;
        };
        NativeComponentConfig result;result.request=nlohmann::json::parse(input,unique);
        const auto& config=result.request;
        std::set<std::string> allowed={"schema","shader_directory","output","artifact_directory",
            "budget_mib","deadline_ms","seed","material","mode","clip"};
        if(cpu_sparse)allowed.insert("host_budget_mib");
        if(!config.is_object())throw std::invalid_argument("native component config fields");
        for(const auto& key:allowed)if(!config.contains(key))throw std::invalid_argument("native component config field missing");
        if(complete_groups)allowed.insert("stat_readback_mode");
        for(const auto& item:config.items())if(!allowed.count(item.key()))throw std::invalid_argument("unknown native component config key");
        if(config.contains("stat_readback_mode") &&
           (!config.at("stat_readback_mode").is_string() ||
            (config.at("stat_readback_mode")!="per_task" && config.at("stat_readback_mode")!="task_mask")))
            throw std::invalid_argument("native component statistics readback mode");
        const auto number=[&](const nlohmann::json& value) {
            if(!value.is_number_integer()||(!value.is_number_unsigned()&&value.get<int64_t>()<0)||value.get<uint64_t>()>UINT32_MAX)
                throw std::invalid_argument("native component unsigned integer");
            return value.get<uint32_t>();
        };
        const auto budget=number(config.at("budget_mib"));
        if(cpu_sparse&&number(config.at("host_budget_mib"))!=128u)
            throw std::invalid_argument("CPU sparse host budget must be128MiB");
        if(config.at("schema")!="gpu_fill_native_component_v1"||
           (complete_groups ? (budget!=32u && budget!=64u && budget!=128u) : budget!=32u)||
           number(config.at("material"))!=4u||config.at("mode")!="same_color"||config.at("clip")!="inactive")
            throw std::invalid_argument("native component requires material4 same-color inactive-clip and an allowed budget");
        const auto deadline=number(config.at("deadline_ms"));
        if(deadline<1u||deadline>60000u)throw std::invalid_argument("native component deadline must be1..60000ms");
        const auto& seed=config.at("seed");
        if(!seed.is_array()||seed.size()!=4u)throw std::invalid_argument("native component fixed seed");
        for(size_t i=0;i<4u;++i)if(number(seed.at(i))!=(i==0u?1141818u:0u))
            throw std::invalid_argument("native component seed differs from saved-orange-region");
        result.shader_directory=std::filesystem::u8path(config.at("shader_directory").get<std::string>());
        result.output=std::filesystem::u8path(config.at("output").get<std::string>());
        result.artifact_directory=std::filesystem::u8path(config.at("artifact_directory").get<std::string>());
        if(!result.shader_directory.is_absolute()||!result.output.is_absolute()||!result.artifact_directory.is_absolute()||
           result.output.filename()!="native-component.json"||!std::filesystem::is_directory(result.output.parent_path())||
           std::filesystem::exists(result.output)||!std::filesystem::is_directory(result.artifact_directory)||
           std::filesystem::is_symlink(result.artifact_directory)||!std::filesystem::is_empty(result.artifact_directory)||
           std::filesystem::weakly_canonical(result.artifact_directory)!=std::filesystem::weakly_canonical(result.output.parent_path())/"artifacts")
            throw std::invalid_argument("native component requires fresh isolated absolute output/artifacts paths");
        if(cpu_sparse) {
            if(!std::filesystem::is_regular_file(result.shader_directory/"resident_contour.vs"))
                throw std::invalid_argument("CPU sparse contour shader missing");
        } else {
            for(const char* name:{"canonical.cs","block_source.cs","component_labels.cs","component_claim.cs",
                    "component_port_pack.cs","component_cache_probe.cs","component_contacts.cs"})
                if(!std::filesystem::is_regular_file(result.shader_directory/name))throw std::invalid_argument("native component shader missing");
        }
        if(complete_groups)for(const char* name:{"complete_group_census.cs","complete_group_pack.cs","complete_group_replay.cs"})
            if(!std::filesystem::is_regular_file(result.shader_directory/name))throw std::invalid_argument("complete-group shader missing");
        return result;
    }
};
}
