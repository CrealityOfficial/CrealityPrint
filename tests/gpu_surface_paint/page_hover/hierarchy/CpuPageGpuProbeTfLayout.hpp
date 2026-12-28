#pragma once
#include <nlohmann/json.hpp>
#include <cstdint>
#include <string>
namespace Slic3r::GUI::PageHoverTest::large_oracle {
// The observed driver enumerates legacy TF results differently from the requested
// list. Correlate each API by name; never infer byte layout from enumeration.
// Admit only exact named types AND independently queried offsets/buffer/stride.
inline bool cpu_page_gpu_probe_tf_layout_matches(const nlohmann::json& value,uint32_t expected_program=0)noexcept {
    try {
        if(value.at("schema")!="gpu_contour_tf_layout_v1"||value.at("program").get<uint32_t>()==0||
           (expected_program&&value.at("program").get<uint32_t>()!=expected_program)||value.at("current_program")!=value.at("program")||
           value.at("linked")!=1||value.at("count")!=2||value.at("mode")!=35980||value.at("error_before")!=0||value.at("query_error")!=0||
           value.at("layout_query_supported")!=true||value.at("varying_resource_count")!=2||value.at("buffer_resource_count")!=1)return false;
        const auto named=[&](const nlohmann::json& rows,bool resources) {
            if(!rows.is_array()||rows.size()!=2)return false;uint32_t names=0,indices=0;
            for(const auto& row:rows){
                const auto& name=row.at("name").get_ref<const std::string&>();const uint32_t bit=name=="gl_Position"?1u:name=="clipped"?2u:0u;
                const auto index=row.at("index").get<uint32_t>();if(!bit||(names&bit)||index>1||(indices&(1u<<index)))return false;
                names|=bit;indices|=1u<<index;
                if(row.at("type")!=(bit==1u?35666:5126)||row.at(resources?"array_size":"size")!=1||row.at("error")!=0)return false;
                if(resources){if(row.at("offset")!=(bit==1u?0:16)||row.at("buffer_index")!=0)return false;}
                else if(row.at("length").get<size_t>()!=name.size())return false;
            }
            return names==3u&&indices==3u;
        };
        if(!named(value.at("legacy"),false)||!named(value.at("varyings"),true))return false;
        const auto& buffers=value.at("buffers");if(!buffers.is_array()||buffers.size()!=1)return false;const auto& buffer=buffers.at(0);
        return buffer.at("index")==0&&buffer.at("binding")==0&&buffer.at("stride")==20&&buffer.at("active_variables")==2&&buffer.at("error")==0;
    }catch(...){return false;}
}
}
