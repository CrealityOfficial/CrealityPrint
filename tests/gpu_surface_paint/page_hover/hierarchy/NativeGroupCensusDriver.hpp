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
struct NativeGroupCensusConfig {
    nlohmann::json request;
    std::filesystem::path shader_directory, output, ranges_manifest;
    static NativeGroupCensusConfig load(const std::filesystem::path& path) {
        std::ifstream input(path,std::ios::binary);
        if(!input) throw std::invalid_argument("group census config missing");
        std::vector<std::set<std::string>> keys;
        const auto unique=[&](int,nlohmann::json::parse_event_t event,nlohmann::json& value) {
            if(event==nlohmann::json::parse_event_t::object_start) keys.emplace_back();
            if(event==nlohmann::json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                throw std::invalid_argument("duplicate group census config key");
            if(event==nlohmann::json::parse_event_t::object_end) keys.pop_back();
            return true;
        };
        NativeGroupCensusConfig result; result.request=nlohmann::json::parse(input,unique);
        const auto& config=result.request;
        const std::set<std::string> allowed={"schema","shader_directory","output","ranges_manifest","budget_mib","deadline_ms","block_roots","material","mode","clip"};
        if(!config.is_object() || config.size()!=allowed.size()) throw std::invalid_argument("group census config fields");
        for(const auto& item:config.items()) if(!allowed.count(item.key())) throw std::invalid_argument("unknown group census config key");
        const auto number=[](const nlohmann::json& value) {
            if(!value.is_number_integer() || (!value.is_number_unsigned() && value.get<int64_t>()<0) || value.get<uint64_t>()>UINT32_MAX)
                throw std::invalid_argument("group census unsigned integer");
            return value.get<uint32_t>();
        };
        const auto budget=number(config.at("budget_mib")); const auto deadline=number(config.at("deadline_ms"));
        if(config.at("schema")!="gpu_fill_group_census_v1" || (budget!=32 && budget!=64 && budget!=128) ||
           deadline<1 || deadline>180000 || number(config.at("block_roots"))!=256 || number(config.at("material"))!=4 ||
           config.at("mode")!="same_color" || config.at("clip")!="inactive") throw std::invalid_argument("unsupported group census request");
        result.shader_directory=std::filesystem::u8path(config.at("shader_directory").get<std::string>());
        result.output=std::filesystem::u8path(config.at("output").get<std::string>());
        result.ranges_manifest=std::filesystem::u8path(config.at("ranges_manifest").get<std::string>());
        if(!result.shader_directory.is_absolute() || !result.output.is_absolute() || !result.ranges_manifest.is_absolute() ||
           result.output.filename()!="native-group-census.json" || !std::filesystem::is_directory(result.output.parent_path()) ||
           std::filesystem::exists(result.output) || !std::filesystem::is_regular_file(result.ranges_manifest))
            throw std::invalid_argument("group census requires fresh absolute output and existing ranges manifest");
        for(const char* name:{"canonical.cs","block_source.cs","block_build.cs","block_pack.cs","component_labels.cs","component_claim.cs","component_port_pack.cs","component_cache_probe.cs","component_contacts.cs","complete_group_census.cs"})
            if(!std::filesystem::is_regular_file(result.shader_directory/name)) throw std::invalid_argument("group census shader missing");
        return result;
    }
};
}
