#pragma once
#include "../Hooks.hpp"
#include "BlockWindow.hpp"
#include "BlockDiagnostics.hpp"
#include "BorrowedFacetNeighborsSelfTest.hpp"
#include "slic3r/GUI/GpuSurfacePaint/Rendering/MeshResources.hpp"
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r::GUI::PageHoverTest {
struct NativeWindowConfig {
    static constexpr uint32_t source_facets=8461756;
    std::filesystem::path shader_directory,output;
    BlockWindow window;
    BlockDiagnosticConfig diagnostics;
    bool fail_export_once=false;
    uint32_t budget_mib=32,block_roots=256;
    static NativeWindowConfig load(const std::filesystem::path& path) {
        std::ifstream input(path,std::ios::binary);
        if(!input)throw std::invalid_argument("native window config missing");
        std::vector<std::set<std::string>> keys;
        const auto unique=[&](int,nlohmann::json::parse_event_t event,nlohmann::json& value) {
            if(event==nlohmann::json::parse_event_t::object_start)keys.emplace_back();
            if(event==nlohmann::json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
                throw std::invalid_argument("duplicate native window config key");
            if(event==nlohmann::json::parse_event_t::object_end)keys.pop_back();
            return true;
        };
        const auto json=nlohmann::json::parse(input,unique);
        const std::set<std::string> allowed={"schema","shader_directory","output","budget_mib","block_roots",
            "root_begin","root_count","max_blocks","deadline_ms","diagnostics"};
        if(!json.is_object() || json.size()!=(json.contains("diagnostics")?10u:9u))throw std::invalid_argument("native window config fields");
        for(const auto& item:json.items())if(!allowed.count(item.key()))throw std::invalid_argument("unknown native window config key");
        if(json.at("schema")!="gpu_fill_native_window_v1")throw std::invalid_argument("native window config schema");
        const auto number=[&](const char* key) {
            const auto& v=json.at(key);
            if(!v.is_number_integer() || (!v.is_number_unsigned()&&v.get<int64_t>()<0))
                throw std::invalid_argument(std::string("native window unsigned integer: ")+key);
            const auto value=v.get<uint64_t>();
            if(value>UINT32_MAX)throw std::invalid_argument("native window integer overflow");
            return uint32_t(value);
        };
        NativeWindowConfig result;
        result.budget_mib=number("budget_mib");result.block_roots=number("block_roots");
        if(result.budget_mib!=32&&result.budget_mib!=64&&result.budget_mib!=128)
            throw std::invalid_argument("native window budget must be32/64/128MiB");
        if(result.block_roots!=256&&result.block_roots!=1024&&result.block_roots!=4096)
            throw std::invalid_argument("native window block size");
        result.window=BlockWindow::bounded(source_facets,number("root_begin"),number("root_count"),
            number("max_blocks"),number("deadline_ms"));
        result.shader_directory=std::filesystem::u8path(json.at("shader_directory").get<std::string>());
        result.output=std::filesystem::u8path(json.at("output").get<std::string>());
        if(!result.output.is_absolute() || !std::filesystem::is_directory(result.output.parent_path()) ||
            std::filesystem::exists(result.output) || !result.shader_directory.is_absolute())
            throw std::invalid_argument("native window needs fresh absolute output and shader paths");
        for(const char* name:{"canonical.cs","block_source.cs","block_build.cs","block_pack.cs"})
            if(!std::filesystem::is_regular_file(result.shader_directory/name))throw std::invalid_argument("native block shader missing");
        if(json.contains("diagnostics")) {
            const auto& d=json.at("diagnostics");
            if(!d.is_object() || d.size()!=(d.contains("fail_export_once")?4u:3u) || !d.contains("retain_valid") ||
                !d.contains("artifact_directory") || !d.contains("final_ranges") ||
                !d.at("retain_valid").is_boolean() || !d.at("final_ranges").is_array())
                throw std::invalid_argument("native diagnostic config fields");
            if(d.contains("fail_export_once")) {
                if(!d.at("fail_export_once").is_boolean())throw std::invalid_argument("native export fault boolean");
                result.fail_export_once=d.at("fail_export_once").get<bool>();
            }
            auto& diagnostic=result.diagnostics;diagnostic.enabled=true;
            diagnostic.retain_valid=d.at("retain_valid").get<bool>();
            const auto artifacts=std::filesystem::u8path(d.at("artifact_directory").get<std::string>());
            if(!artifacts.is_absolute() || !std::filesystem::is_directory(artifacts) ||
                std::filesystem::weakly_canonical(artifacts)!=std::filesystem::weakly_canonical(result.output.parent_path())/"artifacts" ||
                artifacts.filename()!="artifacts" || !std::filesystem::is_empty(artifacts))
                throw std::invalid_argument("native diagnostics require fresh isolated artifacts directory");
            diagnostic.artifact_directory=artifacts.string();
            uint32_t next=result.window.begin;
            for(const auto& range:d.at("final_ranges")) {
                if(!range.is_array() || range.size()!=2)throw std::invalid_argument("native diagnostic final range");
                for(const auto& v:range)if(!v.is_number_integer() ||
                    (!v.is_number_unsigned()&&v.get<int64_t>()<0) || v.get<uint64_t>()>UINT32_MAX)
                    throw std::invalid_argument("native diagnostic final range integer");
                const auto first=range.at(0).get<uint32_t>(),count=range.at(1).get<uint32_t>();
                if(first!=next || !count || count>result.block_roots || count>result.window.end-next ||
                    diagnostic.final_ranges.size()==64)throw std::invalid_argument("native diagnostic final range coverage");
                diagnostic.final_ranges.emplace_back(first,count);next+=count;
            }
            if(!diagnostic.final_ranges.empty() && next!=result.window.end)
                throw std::invalid_argument("native diagnostic incomplete final ranges");
        }
        return result;
    }
};

inline nlohmann::json run_native_block_window(const NativeWindowConfig& config,const GpuPaintMeshResources& source,
    const TriangleMesh& mesh,const SurfacePaintFacetTopology& neighbors) {
    using Clock=std::chrono::steady_clock;
    const auto collect=[] {
        const auto deadline=Clock::now()+std::chrono::seconds(30);
        for(;;) {
            auto result=command({{"action","collect_block_retirement"}}).at("block_retirement");
            if(result.at("pending_batches")==0)return result;
            if(Clock::now()>=deadline)throw std::runtime_error("native block retirement deadline");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    nlohmann::json request={{"action","arm"},{"engine","blocks"},{"directory",config.shader_directory.string()},
        {"budget_mib",config.budget_mib},{"block_roots",config.block_roots},
        {"window",{{"root_begin",config.window.begin},{"root_count",config.window.end-config.window.begin},
            {"max_blocks",config.window.max_blocks},{"deadline_ms",config.window.deadline_ms}}}};
    if(config.diagnostics.enabled)request["diagnostics"]={{"retain_valid",config.diagnostics.retain_valid},
        {"artifact_directory",config.diagnostics.artifact_directory},{"final_ranges",config.diagnostics.final_ranges}};
    auto armed=command(request,&source);
    nlohmann::json state=armed;
    std::string failure;
    const auto export_fault=std::filesystem::path(config.diagnostics.artifact_directory)/"attempt-0.packed";
    bool export_fault_created=false;
    try {
        if(config.fail_export_once) {
            // An owned empty directory produces a real ofstream open failure
            // after the GPU row has completed and the ledger has been recorded.
            export_fault_created=std::filesystem::create_directory(export_fault);
            if(!export_fault_created)throw std::runtime_error("native export fault target is not fresh");
        }
        const auto deadline=Clock::now()+std::chrono::milliseconds(config.window.deadline_ms)+std::chrono::seconds(5);
        do {
            state=advance_block_window(source,mesh,neighbors);
            if(state.at("state")=="rejected") {
                failure="native block rejected: "+state.at("error").get<std::string>();break;
            }
            if(state.at("state")=="block_scan_finished")break;
            if(Clock::now()>=deadline)throw std::runtime_error("native window step deadline");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }while(true);
    }catch(const std::exception& error) {
        failure=error.what();
    }catch(...) {
        failure="unknown native block failure";
    }
    if(state.at("blocks").at("source").at("identity")!=armed.at("blocks").at("source").at("identity"))
        failure="native window source identity changed";
    // Preserve rejected ledger/status/timings before ownership is retired. The
    // runner rejects native_error and never qualifies these records as success.
    release(nullptr);nlohmann::json retirement=nullptr;
    try{retirement=collect();}catch(const std::exception& error){
        if(!failure.empty())failure+="; ";failure+="retirement: "+std::string(error.what());
    }
    if(export_fault_created) {
        std::error_code error;std::filesystem::remove(export_fault,error);
        if(error){if(!failure.empty())failure+="; ";failure+="owned export fault cleanup: "+error.message();}
    }
    return {{"schema","gpu_fill_native_window_v1"},{"native_pid",uint64_t(GetCurrentProcessId())},
        {"gui_started",false},{"hidden_context",true},{"source_facets",source.source_facet_count},
        {"native_state",state.value("state",std::string("rejected"))},{"native_error",failure},
        {"neighbor_input","borrowed_production_facet_topology"},{"source_origin","StoreProjection"},
        {"arm_source",armed.at("blocks").at("source")},{"block_window",state.at("blocks")},
        {"retirement",retirement},{"acceptance_complete",false},{"gui_outline_tested",false}};
}
}
